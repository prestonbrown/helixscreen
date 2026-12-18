#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for platform hook files.
# Verifies the hook contract (all required functions defined),
# shellcheck compliance, and basic syntax validity.

load helpers

HOOKS_DIR="assets/config/platform"
HOOK_FILES="hooks-qidi.sh hooks-cc1.sh hooks-ad5m-forgex.sh hooks-ad5m-kmod.sh hooks-ad5m-zmod.sh hooks-pi.sh hooks-k1.sh hooks-k2.sh hooks-snapmaker-u1.sh"
REQUIRED_FUNCTIONS="platform_stop_competing_uis platform_enable_backlight platform_wait_for_services platform_pre_start platform_post_stop"

# --- Hook contract tests: every hook file must define all 5 functions ---

@test "forgex hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-ad5m-forgex.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

@test "kmod hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-ad5m-kmod.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

@test "pi hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-pi.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

@test "zmod hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-ad5m-zmod.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

# The ad5m-zmod hook is shared by AD5M-ZMOD and AD5X (scripts/lib/installer/main.sh
# maps platform ad5x -> hook ad5m-zmod). Its app-log path must stay under
# /opt/config: ghzserg's TAR_CONFIG archiver collects /opt/config/ (plus
# /usr/prog/config/, /usr/data/logs/ on AD5X and /data/logFiles/ on AD5M) and
# nothing under /data/.helixscreen/, so moving the log back to /data makes it
# invisible to every support archive a user can send us. That is the exact
# regression that reopens #1249.
@test "zmod hook logs under /opt/config so ZMOD's TAR_CONFIG archives it" {
    run sh -c '
        HOOKS_DIR="'"$HOOKS_DIR"'"
        . "$HOOKS_DIR/hooks-ad5m-zmod.sh"
        # Neutralize the hook side effects; we only want the exported vars.
        mkdir() { :; }
        touch() { :; }
        platform_pre_start >/dev/null 2>&1
        echo "dest=$HELIX_LOG_DEST"
        echo "file=$HELIX_LOG_FILE"
    '
    [ "$status" -eq 0 ]

    # The file sink must be explicitly selected — "auto" never resolves to File.
    contains "dest=file" "$output"

    log_file=$(echo "$output" | sed -n 's/^file=//p')
    [ -n "$log_file" ]
    case "$log_file" in
        /opt/config/*) ;;
        *) echo "HELIX_LOG_FILE must live under /opt/config/ (got '$log_file')" >&2
           return 1 ;;
    esac

    # NOT helixscreen.log: ghzserg's S80helixscreen init script owns that name
    # in the same directory for the launcher/stderr redirect stream.
    case "$log_file" in
        */helixscreen.log)
           echo "HELIX_LOG_FILE collides with ghzserg's launcher redirect target" >&2
           return 1 ;;
    esac
}

@test "zmod hook creates its log directory before the app needs it" {
    grep -q 'mkdir -p "/opt/config/mod_data/log"' "$HOOKS_DIR/hooks-ad5m-zmod.sh"
}

@test "zmod hook keeps rotation tight for the 107 MB AD5M" {
    run sh -c '
        HOOKS_DIR="'"$HOOKS_DIR"'"
        . "$HOOKS_DIR/hooks-ad5m-zmod.sh"
        mkdir() { :; }
        touch() { :; }
        platform_pre_start >/dev/null 2>&1
        echo "bytes=$HELIX_LOG_ROTATE_BYTES files=$HELIX_LOG_ROTATE_FILES"
    '
    [ "$status" -eq 0 ]
    contains "bytes=1048576" "$output"
    [[ "$output" == *"files=3"* ]]
}

@test "k1 hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-k1.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

@test "snapmaker-u1 hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-snapmaker-u1.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

# --- Shellcheck compliance ---

@test "forgex hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-ad5m-forgex.sh"
}

@test "kmod hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-ad5m-kmod.sh"
}

@test "pi hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-pi.sh"
}

@test "zmod hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-ad5m-zmod.sh"
}

@test "k1 hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-k1.sh"
}

@test "snapmaker-u1 hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-snapmaker-u1.sh"
}

# --- Syntax validity ---

@test "forgex hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-ad5m-forgex.sh"
}

@test "kmod hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-ad5m-kmod.sh"
}

@test "pi hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-pi.sh"
}

@test "zmod hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-ad5m-zmod.sh"
}

@test "k1 hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-k1.sh"
}

@test "snapmaker-u1 hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-snapmaker-u1.sh"
}

@test "k2 hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-k2.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

@test "k2 hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-k2.sh"
}

@test "k2 hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-k2.sh"
}

# A mock server left running by a failed assertion would never exit.
MOCK_SERVER_PID=""
teardown() {
    [ -n "$MOCK_SERVER_PID" ] && kill "$MOCK_SERVER_PID" 2>/dev/null
    MOCK_SERVER_PID=""
    return 0
}

@test "k2 gate writes splash heartbeat and detects a ready Moonraker fast" {
    # Behavioral check of the Moonraker gate: against an already-ready endpoint
    # it must return 0 quickly and leave the splash status file in the
    # "ready/handing off" state. Uses a local mock HTTP server so the test
    # never touches a real printer.
    command -v python3 >/dev/null 2>&1 || skip "python3 not available"

    local port status_file port_file
    status_file="$BATS_TEST_TMPDIR/splash-status"
    port_file="$BATS_TEST_TMPDIR/port"

    # Mock Moonraker /server/info on an ephemeral port: a fixed port collides
    # with a concurrent run of this test, whose teardown kills the server this
    # one is polling. The port file appears only once the socket is listening.
    python3 -c "
import http.server, os
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self): self.send_response(200); self.end_headers(); self.wfile.write(b'{}')
    def log_message(self, *a): pass
s = http.server.HTTPServer(('127.0.0.1', 0), H)
open('$port_file.tmp', 'w').write(str(s.server_address[1]))
os.rename('$port_file.tmp', '$port_file')
s.serve_forever()
" &
    MOCK_SERVER_PID=$!
    local i
    for i in $(seq 1 600); do
        [ -s "$port_file" ] && break
        sleep 0.1
    done
    [ -s "$port_file" ]
    port="$(cat "$port_file")"

    # The generous timeout only absorbs a loaded box; the elapsed bound is
    # what proves a ready server is detected on the first poll.
    local start=$SECONDS
    HELIX_MOONRAKER_READY_URL="http://127.0.0.1:$port/server/info" \
        HELIX_MOONRAKER_WAIT_TIMEOUT=60 \
        HELIX_SPLASH_STATUS_FILE="$status_file" \
        bash -c ". '$HOOKS_DIR/hooks-k2.sh'; platform_wait_for_services"
    local elapsed=$((SECONDS - start))

    [ "$elapsed" -le 5 ]
    grep -q "HelixScreen" "$status_file"
}

@test "k2 gate times out cleanly and marks splash 'no printer'" {
    command -v python3 >/dev/null 2>&1 || skip "python3 not available"

    local tmp status_file
    tmp="$(mktemp -d)"
    status_file="$tmp/splash-status"

    # Point at a closed port with a short timeout: gate must return non-zero
    # and leave the "starting without printer" message for the splash.
    run env HELIX_MOONRAKER_READY_URL="http://127.0.0.1:1/server/info" \
        HELIX_MOONRAKER_WAIT_TIMEOUT=2 \
        HELIX_SPLASH_STATUS_FILE="$status_file" \
        bash -c ". '$HOOKS_DIR/hooks-k2.sh'; platform_wait_for_services"

    [ "$status" -ne 0 ]
    grep -q "without printer" "$status_file"
    rm -rf "$tmp"
}

# The restore that follows /etc/init.d/app's stop races nothing: the stop's
# killall -9 takes any live web-server down and a killed pid leaves the
# table within ~0.03s (measured on the K2 Plus), before the restore samples
# it — and a killed instance is procd's job to respawn. Nothing may wait
# between the disable and the restore (prestonbrown/helixscreen#1617).
@test "k2 stop-and-restore restores immediately — no sleep before the restore" {
    local sleeps="$BATS_TEST_TMPDIR/sleep_calls" calls="$BATS_TEST_TMPDIR/pidof_calls"
    mock_command_script "sleep" 'echo x >> "'"$sleeps"'"'
    mock_command_script "killall" 'exit 0'
    mock_command_script "pidof" 'echo x >> "'"$calls"'" 2>/dev/null; exit 1'

    # Neither /etc/init.d path exists on a test host, so the restore falls
    # through to the pidof-guarded elif; the function's return value is the
    # guard's, not the thing under test.
    run bash -c ". '$HOOKS_DIR/hooks-k2.sh'; platform_stop_competing_uis || true"

    [ "$status" -eq 0 ]
    # The restore was reached (its pidof guard sampled) and nothing slept.
    [ -f "$calls" ]
    [ ! -f "$sleeps" ]
}

# --- Init script integration tests ---

INIT_SCRIPT="config/helixscreen.init"

@test "init script defines no-op defaults" {
    # The no-op defaults should be defined even without a hook file present
    grep -q 'platform_stop_competing_uis().*:' "$INIT_SCRIPT"
    grep -q 'platform_enable_backlight().*:' "$INIT_SCRIPT"
    grep -q 'platform_wait_for_services().*:' "$INIT_SCRIPT"
    grep -q 'platform_pre_start().*:' "$INIT_SCRIPT"
    grep -q 'platform_post_stop().*:' "$INIT_SCRIPT"
}

@test "init script sources platform hooks" {
    grep -q 'PLATFORM_HOOKS' "$INIT_SCRIPT"
    grep -q '\. "\$PLATFORM_HOOKS"' "$INIT_SCRIPT"
}

@test "init script has no inline backlight function" {
    # The enable_backlight function should no longer exist
    ! grep -q '^enable_backlight()' "$INIT_SCRIPT"
}

@test "init script has no inline Moonraker wait function" {
    # The wait_for_moonraker function should no longer exist
    ! grep -q '^wait_for_moonraker()' "$INIT_SCRIPT"
}

@test "init script has no inline competing UI function" {
    # The stop_competing_uis function should no longer exist
    ! grep -q '^stop_competing_uis()' "$INIT_SCRIPT"
}

@test "init script calls platform hooks in start" {
    grep -q 'platform_pre_start' "$INIT_SCRIPT"
    grep -q 'platform_stop_competing_uis' "$INIT_SCRIPT"
    grep -q 'platform_enable_backlight' "$INIT_SCRIPT"
    grep -q 'platform_wait_for_services' "$INIT_SCRIPT"
}

@test "init script calls platform hooks in stop" {
    grep -q 'platform_post_stop' "$INIT_SCRIPT"
}

@test "init script passes sh syntax check" {
    sh -n "$INIT_SCRIPT"
}

@test "init script has start/stop/restart/status cases" {
    grep -q 'start)' "$INIT_SCRIPT"
    grep -q 'stop)' "$INIT_SCRIPT"
    grep -q 'restart' "$INIT_SCRIPT"
    grep -q 'status)' "$INIT_SCRIPT"
}

@test "cc1 hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-cc1.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1 || exit 1
      done )
}

# Runs the cc1 stop hook with `pidof` reporting $1 as the only running UI and
# the signalling and sleeping commands recorded instead of executed.
run_cc1_stop_hook() {
    run sh -c '
        . "$1"
        pidof() { [ "$1" = "$RUNNING_UI" ] && echo 4242; }
        ps() { :; }
        killall() { echo "killall $*"; }
        sleep() { echo "sleep $*"; }
        platform_stop_competing_uis
    ' sh "$HOOKS_DIR/hooks-cc1.sh"
}

@test "cc1 stop hook signals a running competing UI, then waits a second" {
    RUNNING_UI=guppyscreen run_cc1_stop_hook
    [ "$status" -eq 0 ]
    echo "$output" | grep -qx "killall guppyscreen"
    echo "$output" | grep -qx "sleep 1"
}

@test "cc1 stop hook does not wait when nothing was running" {
    RUNNING_UI=none run_cc1_stop_hook
    [ "$status" -eq 0 ]
    ! echo "$output" | grep -q "sleep"
    ! echo "$output" | grep -q "killall"
}

@test "qidi hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-qidi.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

# The hook ships to the device and runs at boot with none of the installer
# library available, so it carries its own copy of what the stock screen looks
# like. Two hand-written copies of one rule drift; this is the gate.
@test "qidi hook and the installer agree on the stock screen's shape" {
    run sh -c '
        . scripts/lib/installer/competing_uis.sh
        want_bins="$QIDI_STOCK_UI_BINS"
        want_pat="$QIDI_STOCK_UI_EXEC_PATTERN"
        unset QIDI_STOCK_UI_BINS QIDI_STOCK_UI_EXEC_PATTERN
        . assets/config/platform/hooks-qidi.sh
        [ "$want_bins" = "$QIDI_STOCK_UI_BINS" ] || { echo "BINS drift"; exit 1; }
        [ "$want_pat" = "$QIDI_STOCK_UI_EXEC_PATTERN" ] || { echo "PATTERN drift"; exit 1; }
    '
    [ "$status" -eq 0 ]
}

# The unit must go down before the process is killed: the stock unit is
# Restart=always with StartLimitIntervalSec=0 and its start script relaunches
# the client under taskset, so a kill while the unit is live respawns it.
@test "qidi hook: the unit loop comes before the process loop" {
    local hook="$HOOKS_DIR/hooks-qidi.sh" unit_line bin_line
    unit_line=$(grep -nF 'for _qidi_path in /etc/systemd/system' "$hook" | cut -d: -f1)
    bin_line=$(grep -nF 'for _qidi_bin in $QIDI_STOCK_UI_BINS' "$hook" | cut -d: -f1)
    [ -n "$unit_line" ]
    [ -n "$bin_line" ]
    [ "$unit_line" -lt "$bin_line" ]
}

# --- Bundle integrity tests ---

@test "bundled installer passes syntax check" {
    sh -n "$INSTALL_BUNDLE"
}

@test "bundled installer contains configure_platform" {
    grep -q 'configure_platform' "$INSTALL_BUNDLE"
}

@test "bundled installer contains deploy_platform_hooks" {
    grep -q 'deploy_platform_hooks' "$INSTALL_BUNDLE"
}

@test "bundled installer contains detect_klipper_user" {
    grep -q 'detect_klipper_user' "$INSTALL_BUNDLE"
}

@test "bundled installer contains record_disabled_service" {
    grep -q 'record_disabled_service' "$INSTALL_BUNDLE"
}

@test "bundled installer contains fix_install_ownership" {
    grep -q 'fix_install_ownership' "$INSTALL_BUNDLE"
}

@test "bundled installer contains detect_pi_install_dir function" {
    grep -q 'detect_pi_install_dir()' "$INSTALL_BUNDLE"
}

@test "bundled installer calls detect_pi_install_dir in Pi branch" {
    # The Pi branch of set_install_paths must call detect_pi_install_dir
    grep -A5 'detect_klipper_user' "$INSTALL_BUNDLE" | grep -q 'detect_pi_install_dir'
}

@test "bundled installer captures _USER_INSTALL_DIR" {
    grep -q '_USER_INSTALL_DIR=' "$INSTALL_BUNDLE"
}

# --- Parity tests: platform.sh functions must exist in bundled install.sh ---
# These catch the case where a function is added to platform.sh but not
# to the bundled installer (which is a separate copy of the modules).

@test "parity: all platform.sh functions exist in bundled installer" {
    # Extract function names from platform.sh
    local funcs
    funcs=$(grep -E '^[a-z_]+\(\)' scripts/lib/installer/platform.sh | sed 's/().*//')
    for func in $funcs; do
        if ! grep -q "${func}()" "$INSTALL_BUNDLE"; then
            echo "MISSING in install.sh: ${func}()"
            return 1
        fi
    done
}

@test "parity: Pi branch in install.sh matches platform.sh" {
    # Both files should call detect_pi_install_dir (not hardcode /opt/helixscreen)
    # in their Pi/else branch of set_install_paths
    refute_sh "grep -A3 'Pi and other platforms' "$INSTALL_BUNDLE" | grep -q 'INSTALL_DIR=\"/opt/helixscreen\"'"
    refute_sh "grep -A3 'Pi and other platforms' scripts/lib/installer/platform.sh | grep -q 'INSTALL_DIR=\"/opt/helixscreen\"'"
}

# --- Snapmaker U1 remote screen (fb-http) ---

@test "snapmaker-u1 hooks define remote-screen functions" {
    ( . "$HOOKS_DIR/hooks-snapmaker-u1.sh"
      for func in _remote_screen_enabled start_remote_screen stop_remote_screen; do
          type "$func" >/dev/null 2>&1
      done )
}

@test "start_remote_screen is a no-op when fb-http is absent" {
    run sh -c '
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        HELIX_FB_HTTP="/nonexistent/fb-http.py"
        HELIX_REMOTE_SCREEN_PID="$(mktemp -u)"
        start_remote_screen
        rc=$?
        [ ! -f "$HELIX_REMOTE_SCREEN_PID" ] || echo "PIDFILE-CREATED"
        exit $rc
    '
    [ "$status" -eq 0 ]
    [[ "$output" != *"PIDFILE-CREATED"* ]]
}

@test "stop_remote_screen clears a stale pidfile safely" {
    run sh -c '
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        pf="$(mktemp)"
        echo 999999 > "$pf"          # a PID that is not running
        HELIX_REMOTE_SCREEN_PID="$pf"
        stop_remote_screen
        rc=$?
        [ ! -f "$pf" ] || echo "PIDFILE-LEFT"
        exit $rc
    '
    [ "$status" -eq 0 ]
    [[ "$output" != *"PIDFILE-LEFT"* ]]
}

@test "platform_pre_start starts remote screen; post_stop stops it" {
    # Both hooks must reference the remote-screen lifecycle so the feature is
    # actually wired into HelixScreen's start/stop path.
    grep -A25 '^platform_pre_start()' "$HOOKS_DIR/hooks-snapmaker-u1.sh" | grep -q 'start_remote_screen'
    grep -A15 '^platform_post_stop()' "$HOOKS_DIR/hooks-snapmaker-u1.sh" | grep -q 'stop_remote_screen'
}

@test "start_remote_screen never logs fb-http to a /tmp file" {
    # fb-http is long-lived and /screen/ is polled continuously, so its raw request
    # log is unbounded. On the U1 /tmp is tmpfs, and an unbounded log there starves
    # Klipper (the 498 MB tmpfs-fill failure).
    refute grep -q '/tmp/fb-http' "$HOOKS_DIR/hooks-snapmaker-u1.sh"
}

@test "the fb-http log filter keeps startup lines and errors, once each, up to its cap" {
    run sh -c '
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        log="$(mktemp)"
        HELIX_REMOTE_SCREEN_LOG_MAX=4
        printf "%s\n" \
            "[20:00:00] Touch device: /dev/input/event0, range: 480x320" \
            "[20:00:01] Snapshot: 1234 bytes, etag=abc" \
            "[20:00:02] Touch down at (10, 20)" \
            "[20:00:02] Touch up" \
            "[20:00:03] Tap at (10, 20) -> touch (10, 20)" \
            "[20:00:04] Touch error: [Errno 19] No such device" \
            "[20:00:05] Touch error: [Errno 19] No such device" \
            "Traceback (most recent call last):" \
            "[20:00:06] Snapshot error: boom" \
            "[20:00:07] Touch error: [Errno 5] I/O error" \
            "[20:00:08] Touch error: [Errno 19] No such device" \
            | _remote_screen_log_filter "$log"
        cat "$log"; rm -f "$log"
    '
    [ "$status" -eq 0 ]
    [ "${#lines[@]}" -eq 5 ] || fail "$output"
    [[ "${lines[0]}" == *"] [fb-http] Touch device: /dev/input/event0, range: 480x320" ]] || fail "$output"
    [[ "${lines[1]}" == *"] [fb-http] Touch error: [Errno 19] No such device" ]] || fail "$output"
    [[ "${lines[2]}" == *"] [fb-http] Traceback (most recent call last):" ]] || fail "$output"
    [[ "${lines[3]}" == *"] [fb-http] Snapshot error: boom" ]] || fail "$output"
    [[ "${lines[4]}" == *"] [fb-http] further output dropped" ]] || fail "$output"
    [[ "${lines[0]}" =~ ^\[[0-9]{4}-[0-9]{2}-[0-9]{2}\ [0-9:]{8}\] ]] || fail "$output"
}

@test "start_remote_screen sends fb-http output through the filter into the launcher log" {
    run sh -c '
        stubdir="$(mktemp -d)"
        # Runs the daemon command in the foreground, as -b would in the background.
        printf "%s\n" "#!/bin/sh" "while [ \$# -gt 0 ] && [ \"\$1\" != -- ]; do shift; done" \
            "shift; exec /bin/sh \"\$@\"" > "$stubdir/start-stop-daemon"
        chmod +x "$stubdir/start-stop-daemon"
        PATH="$stubdir:$PATH"
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }
        f="$stubdir/fb-http.py"
        printf "%s\n" "print(\"[20:00:00] Snapshot: 99 bytes\", flush=True)" \
            "print(\"[20:00:01] Touch error: [Errno 19] No such device\", flush=True)" > "$f"
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$stubdir/rs.pid"
        LOGFILE="$stubdir/launcher.log"
        start_remote_screen >/dev/null
        wait
        cat "$LOGFILE"
        rm -rf "$stubdir"
    '
    [ "$status" -eq 0 ]
    contains "[fb-http] Touch error: [Errno 19] No such device" "$output"
    lacks "Snapshot" "$output"
}

@test "start_remote_screen replaces a stale fifo left by an earlier start" {
    run timeout 20 sh -c '
        stubdir="$(mktemp -d)"
        printf "%s\n" "#!/bin/sh" "while [ \$# -gt 0 ] && [ \"\$1\" != -- ]; do shift; done" \
            "shift; exec /bin/sh \"\$@\"" > "$stubdir/start-stop-daemon"
        chmod +x "$stubdir/start-stop-daemon"
        PATH="$stubdir:$PATH"
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }
        f="$stubdir/fb-http.py"
        printf "%s\n" "print(\"[20:00:01] Touch error: [Errno 19] No such device\", flush=True)" > "$f"
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$stubdir/rs.pid"
        mkfifo "$stubdir/rs.pid.fifo"
        LOGFILE="$stubdir/launcher.log"
        start_remote_screen >/dev/null
        wait
        cat "$LOGFILE"
        rm -rf "$stubdir"
    '
    [ "$status" -eq 0 ]
    contains "[fb-http] Touch error: [Errno 19] No such device" "$output"
}

@test "a failed fb-http start releases the log filter and removes its fifo" {
    run timeout 20 sh -c '
        stubdir="$(mktemp -d)"
        printf "#!/bin/sh\nexit 1\n" > "$stubdir/start-stop-daemon"
        chmod +x "$stubdir/start-stop-daemon"
        PATH="$stubdir:$PATH"
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }
        f="$stubdir/fb-http.py"; : > "$f"
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$stubdir/rs.pid"
        LOGFILE="$stubdir/launcher.log"
        start_remote_screen >/dev/null
        echo "PENDING-JOBS: $(jobs -p | tr "\n" " ")"
        wait
        [ ! -e "$stubdir/rs.pid.fifo" ] || echo "FIFO-LEFT"
        echo "RELEASED"
        rm -rf "$stubdir"
    '
    if [ "$status" -ne 0 ]; then
        echo "fb-http failure diagnostics: status=$status (124 = timeout fired)" >&3
        echo "$output" | sed 's/^/  output: /' >&3
    fi
    [ "$status" -eq 0 ]
    contains "RELEASED" "$output"
    lacks "FIFO-LEFT" "$output"
}

@test "a failed fb-http start releases a log filter that opens its fifo late" {
    [ -d "/proc/$$" ] || skip "needs /proc to hold the filter child"
    local stubdir="$BATS_TEST_TMPDIR/late-fifo"
    local real_rm
    real_rm="$(command -v rm)"
    mkdir -p "$stubdir"
    cat > "$stubdir/start-stop-daemon" <<'STUB'
#!/bin/sh
set -f
children=""
if [ -r "/proc/$PPID/task/$PPID/children" ]; then
    read -r children 2>/dev/null < "/proc/$PPID/task/$PPID/children" || true
else
    for f in /proc/[0-9]*/stat; do
        read -r line 2>/dev/null < "$f" || continue
        rest=${line##*) }
        set -- $rest
        [ "$2" = "$PPID" ] && children="$children ${line%% *}"
    done
fi
for pid in $children; do
    [ "$pid" != "$$" ] || continue
    if kill -STOP "$pid" 2>/dev/null; then
        i=0
        while [ "$i" -lt 100 ]; do
            read -r line 2>/dev/null < "/proc/$pid/stat" || break
            rest=${line##*) }
            case "$rest" in
                T*) break ;;
            esac
            sleep 0.01
            i=$((i + 1))
        done
        printf '%s\n' "$pid" > "${0%/*}/held"
        printf '%s\n' "$pid" > "${0%/*}/held_pid"
        break
    fi
done
exit 1
STUB
    cat > "$stubdir/rm" <<RM
#!/bin/sh
if [ -f "\${0%/*}/held" ]; then
    read -r p < "\${0%/*}/held"
    "$real_rm" -f "\${0%/*}/held"
    kill -CONT "\$p" 2>/dev/null
    : > "\${0%/*}/cont_sent"
    i=0
    while [ "\$i" -lt 200 ]; do
        [ -d "/proc/\$p" ] || break
        w=""
        read -r w 2>/dev/null < "/proc/\$p/wchan" || true
        case "\$w" in
            *partner*|*fifo*|*pipe*) break ;;
        esac
        sleep 0.01
        i=\$((i + 1))
    done
fi
exec "$real_rm" "\$@"
RM
    chmod +x "$stubdir/start-stop-daemon" "$stubdir/rm"
    run timeout 15 sh -c '
        stubdir="$1"
        PATH="$stubdir:$PATH"
        . "$2/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }
        f="$stubdir/fb-http.py"; : > "$f"
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$stubdir/rs.pid"
        LOGFILE="$stubdir/launcher.log"
        start_remote_screen >/dev/null
        wait
        [ ! -e "$stubdir/rs.pid.fifo" ] || echo "FIFO-LEFT"
        echo "RELEASED"
    ' _ "$stubdir" "$HOOKS_DIR"
    if [ "$status" -ne 0 ] && [ -f "$stubdir/held_pid" ]; then
        local held
        read -r held < "$stubdir/held_pid"
        kill -CONT "$held" 2>/dev/null || true
        kill -TERM "$held" 2>/dev/null || true
    fi
    [ -f "$stubdir/cont_sent" ] || fail "filter child was never held and released during rm"
    [ "$status" -eq 0 ]
    contains "RELEASED" "$output"
    lacks "FIFO-LEFT" "$output"
}

@test "stop_remote_screen removes the log fifo" {
    run sh -c '
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        d="$(mktemp -d)"
        echo 999999 > "$d/rs.pid"
        mkfifo "$d/rs.pid.fifo"
        HELIX_REMOTE_SCREEN_PID="$d/rs.pid"
        stop_remote_screen
        [ ! -e "$d/rs.pid.fifo" ] || echo "FIFO-LEFT"
        rm -rf "$d"
    '
    [ "$status" -eq 0 ]
    lacks "FIFO-LEFT" "$output"
}

@test "start_remote_screen discards fb-http output when there is no launcher log" {
    run sh -c '
        stubdir="$(mktemp -d)"
        printf "#!/bin/sh\necho \"\$@\"\n" > "$stubdir/start-stop-daemon"
        chmod +x "$stubdir/start-stop-daemon"
        PATH="$stubdir:$PATH"
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }
        f="$stubdir/fb-http.py"; : > "$f"
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$stubdir/rs.pid"
        unset LOGFILE
        start_remote_screen
        [ ! -e "$stubdir/rs.pid.fifo" ] || echo "FIFO-CREATED"
        rm -rf "$stubdir"
    '
    [ "$status" -eq 0 ]
    contains ">/dev/null 2>&1" "$output"
    lacks "FIFO-CREATED" "$output"
}

@test "backend probe selects DRM flags when fb-http advertises --backend" {
    run sh -c '
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        f="$(mktemp)"
        printf "%s\n" "    parser.add_argument(\"--backend\", default=\"auto\")" > "$f"
        HELIX_FB_HTTP="$f"
        _remote_screen_backend_args
        rm -f "$f"
    '
    [ "$status" -eq 0 ]
    contains "--backend drm" "$output"
    contains "--drm-device /dev/dri/card0" "$output"
    [[ "$output" == *"--drm-wait 60"* ]]
}

@test "backend probe emits no DRM flags on a fbdev-only fb-http" {
    run sh -c '
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        f="$(mktemp)"
        printf "%s\n" "    parser.add_argument(\"--fb\", default=\"/dev/fb0\")" > "$f"
        HELIX_FB_HTTP="$f"
        out="$(_remote_screen_backend_args)"
        [ -z "$out" ] || echo "UNEXPECTED:$out"
        rm -f "$f"
    '
    [ "$status" -eq 0 ]
    lacks "--backend" "$output"
    [[ "$output" != *"UNEXPECTED"* ]]
}

@test "stop_remote_screen does not signal a recycled unrelated PID" {
    # If fb-http died and its PID was recycled to an unrelated process, the stale
    # pidfile must NOT cause that process to be TERM'd. stop_remote_screen verifies
    # the PID's cmdline references fb-http before signaling.
    run sh -c '
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        sleep 30 &                   # stand-in for an unrelated, recycled-PID process
        upid=$!
        pf="$(mktemp)"
        echo "$upid" > "$pf"         # pidfile points at the unrelated live PID
        HELIX_REMOTE_SCREEN_PID="$pf"
        stop_remote_screen
        rc=$?
        if kill -0 "$upid" 2>/dev/null; then echo "SURVIVED"; kill "$upid" 2>/dev/null; fi
        [ ! -f "$pf" ] || echo "PIDFILE-LEFT"
        exit $rc
    '
    [ "$status" -eq 0 ]
    contains "SURVIVED" "$output"      # unrelated process must NOT be killed
    [[ "$output" != *"PIDFILE-LEFT"* ]]  # stale pidfile is still cleaned up
}

@test "start_remote_screen exports HELIX_REMOTE_SCREEN_FB0 on the fbdev path" {
    # On a fbdev-only fb-http (no DRM backend), the hook must export
    # HELIX_REMOTE_SCREEN_FB0 so helix-screen's in-app fb0 mirror activates and
    # fb-http serves the live UI instead of a stale /dev/fb0 frame.
    run sh -c '
        stubdir="$(mktemp -d)"
        printf "#!/bin/sh\nexit 0\n" > "$stubdir/start-stop-daemon"
        chmod +x "$stubdir/start-stop-daemon"
        PATH="$stubdir:$PATH"
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }   # force the toggle on
        f="$(mktemp)"
        printf "%s\n" "    parser.add_argument(\"--fb\", default=\"/dev/fb0\")" > "$f"  # fbdev-only, no --backend
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$(mktemp -u)"
        start_remote_screen
        echo "FB0=${HELIX_REMOTE_SCREEN_FB0:-UNSET}"
        rm -f "$f"; rm -rf "$stubdir"
    '
    [ "$status" -eq 0 ]
    [[ "$output" == *"FB0=/dev/fb0"* ]]
}

@test "start_remote_screen does NOT export HELIX_REMOTE_SCREEN_FB0 on the DRM path" {
    # A DRM-capable fb-http captures /dev/dri/card0 directly; the in-app mirror is
    # unnecessary there, so the env var must stay unset.
    run sh -c '
        stubdir="$(mktemp -d)"
        printf "#!/bin/sh\nexit 0\n" > "$stubdir/start-stop-daemon"
        chmod +x "$stubdir/start-stop-daemon"
        PATH="$stubdir:$PATH"
        . "'"$HOOKS_DIR"'/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }
        f="$(mktemp)"
        printf "%s\n" "    parser.add_argument(\"--backend\", default=\"auto\")" > "$f"  # DRM-capable
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$(mktemp -u)"
        start_remote_screen
        echo "FB0=${HELIX_REMOTE_SCREEN_FB0:-UNSET}"
        rm -f "$f"; rm -rf "$stubdir"
    '
    [ "$status" -eq 0 ]
    [[ "$output" == *"FB0=UNSET"* ]]
}

# --- Forge-X AD5X rig hooks (vendored from the rig's live payload) ---
#
# hooks-ad5x-forgex.sh is a byte-for-byte capture of the platform/hooks.sh the
# rig's payload actually runs (its header records the derivation from
# hooks-ad5x.sh). The installer selects it via HOST_PLATFORM_HOOK_KEY=ad5x-forgex
# (see test_forgex_boot.bats); these tests pin the file itself to the hook
# contract every other hooks file in this directory satisfies.

@test "ad5x-forgex hooks define all required functions" {
    ( . "$HOOKS_DIR/hooks-ad5x-forgex.sh"
      for func in $REQUIRED_FUNCTIONS; do
          type "$func" >/dev/null 2>&1
      done )
}

@test "ad5x-forgex hooks pass shellcheck" {
    shellcheck -s sh "$HOOKS_DIR/hooks-ad5x-forgex.sh"
}

@test "ad5x-forgex hooks have valid sh syntax" {
    sh -n "$HOOKS_DIR/hooks-ad5x-forgex.sh"
}

@test "ad5x-forgex hooks keep durable state out of the synced payload tree" {
    # The payload root is replaceable on every update, so runtime caches must
    # live outside it, in mod_data beside the mod's own state.
    run sh -c '
        HOOKS_DIR="'"$HOOKS_DIR"'"
        . "$HOOKS_DIR/hooks-ad5x-forgex.sh"
        mkdir() { :; }
        touch() { :; }
        platform_pre_start >/dev/null 2>&1
        echo "cache=$HELIX_CACHE_DIR"
        echo "file=$HELIX_LOG_FILE"
    '
    [ "$status" -eq 0 ]
    contains "cache=/opt/config/mod_data/helixscreen-state/cache" "$output"
    [[ "$output" == *"file=/opt/config/mod_data/log/helix.log"* ]]
}

@test "ad5m-forgex backlight runs the script directly from inside the chroot" {
    local T="$BATS_TEST_TMPDIR/bl"
    mkdir -p "$T"
    printf '#!/bin/sh\necho "$*" > "%s/called"\n' "$T" > "$T/backlight.py"
    chmod +x "$T/backlight.py"
    run sh -c '
        . "$1/hooks-ad5m-forgex.sh"
        FORGEX_CHROOT="$2/no-such-chroot"
        FORGEX_BACKLIGHT="$2/backlight.py"
        platform_enable_backlight
    ' _ "$HOOKS_DIR" "$T"

    [ "$status" -eq 0 ] || fail "backlight failed: $output"
    [[ "$output" != *"Could not enable backlight"* ]] || fail "warned from inside the chroot: $output"
    [ "$(cat "$T/called" 2>/dev/null)" = "100" ] || fail "backlight script not run"
}

# A payload install runs the init script inside the mod's chroot, where the
# host's chroot path does not exist. The Moonraker wait still has to happen
# there: it is what keeps the AD5M's ~107MB from both starting at once.
_forgex_wait_in_chroot() {
    local T="$BATS_TEST_TMPDIR/wait"
    mkdir -p "$T/bin"
    printf '#!/bin/sh\necho "$*" >> "%s/wget.calls"\nexit 0\n' "$T" > "$T/bin/wget"
    printf '#!/bin/sh\necho "%s"\n' "$1" > "$T/zconf.sh"
    chmod +x "$T/bin/wget" "$T/zconf.sh"
    run sh -c '
        . "$1/hooks-ad5m-forgex.sh"
        FORGEX_CHROOT="$2/no-such-chroot"
        FORGEX_ZCONF="$2/zconf.sh"
        HELIX_SPLASH_STATUS_FILE="$2/status"
        PATH="$2/bin:$PATH"
        platform_wait_for_services
    ' _ "$HOOKS_DIR" "$T"
}

@test "ad5m-forgex waits for Moonraker from inside the chroot" {
    _forgex_wait_in_chroot 0
    [ "$status" -eq 0 ] || fail "wait failed: $output"
    contains "Moonraker ready" "$output"
    grep -q 'localhost:7125/server/info' "$BATS_TEST_TMPDIR/wait/wget.calls" || fail "Moonraker never polled"
}

@test "ad5m-forgex inside the chroot honors Forge-X's disable_moonraker" {
    _forgex_wait_in_chroot 1
    [ "$status" -eq 0 ] || fail "wait failed: $output"
    contains "Moonraker disabled" "$output"
    [ ! -e "$BATS_TEST_TMPDIR/wait/wget.calls" ] || fail "polled a disabled Moonraker"
}

@test "ad5m-forgex skips the wait on a host with neither the chroot nor zconf" {
    local T="$BATS_TEST_TMPDIR/none"
    mkdir -p "$T"
    run sh -c '
        . "$1/hooks-ad5m-forgex.sh"
        FORGEX_CHROOT="$2/no-such-chroot"
        FORGEX_ZCONF="$2/no-such-zconf.sh"
        platform_wait_for_services
    ' _ "$HOOKS_DIR" "$T"
    [ "$status" -eq 0 ]
    [ -z "$output" ] || fail "unexpected output: $output"
}

# Z-Mod's S80guppyscreen delegates start and stop to S80helixscreen when
# HelixScreen is the display, so calling its stop from our start would stop the
# running HelixScreen. The fixtures are one delegating init, one that only
# names S80helixscreen in a comment, and one plain competing UI.
_guppy_inits() { # dir
    mkdir -p "$1/initd"
    printf '#!/bin/sh\n[ $HELIX -eq 1 ] && /etc/init.d/S80helixscreen "$1"\necho "$1" >> "%s/delegating.log"\n' "$1" > "$1/initd/S80guppyscreen"
    printf '#!/bin/sh\n# not S80helixscreen\necho "$1" >> "%s/mention.log"\n' "$1" > "$1/initd/S81guppyscreen"
    printf '#!/bin/sh\necho "$1" >> "%s/plain.log"\n' "$1" > "$1/initd/S82GuppyScreen"
    chmod +x "$1/initd/"S8*
}

@test "zmod hooks leave a Guppy init that delegates to S80helixscreen alone and end guppyscreen by process" {
    local hook d
    for hook in hooks-ad5x.sh hooks-ad5m-zmod.sh; do
        d="$BATS_TEST_TMPDIR/$hook"
        _guppy_inits "$d"
        mock_command_script "killall" "echo \"\$*\" >> '$d/killall.log'"
        mock_command_script "sleep" 'exit 0'

        HELIX_INITD_DIR="$d/initd" run sh -c ". '$HOOKS_DIR/$hook'; platform_stop_competing_uis"

        [ "$status" -eq 0 ] || fail "$hook: $output"
        [ ! -e "$d/delegating.log" ] || fail "$hook stopped the init that delegates to S80helixscreen"
        [ "$(cat "$d/mention.log" 2>/dev/null)" = stop ] || fail "$hook skipped an init that only mentions S80helixscreen"
        [ "$(cat "$d/plain.log" 2>/dev/null)" = stop ] || fail "$hook did not stop a plain competing UI"
        grep -qx guppyscreen "$d/killall.log" || fail "$hook never ended guppyscreen by process"
    done
}

# A mod chroot without killall: the hook ends guppyscreen through the init
# script's helix_pids. The copy names a killall that cannot exist, since the
# suite's sandbox keeps a killall on PATH.
@test "zmod hooks without killall end guppyscreen through helix_pids" {
    local hook d
    for hook in hooks-ad5x.sh hooks-ad5m-zmod.sh; do
        d="$BATS_TEST_TMPDIR/$hook"
        _guppy_inits "$d"
        sed 's/command -v killall/command -v killall_absent_in_this_test/' \
            "$HOOKS_DIR/$hook" > "$d/hook.sh"
        mock_command_script "sleep" 'exit 0'

        HELIX_INITD_DIR="$d/initd" run sh -c "
            helix_pids() { echo \"\$1\" >> '$d/lookups.log'; [ \"\$1\" = guppyscreen ] && echo 999999; }
            kill() { echo \"\$*\" >> '$d/kills.log'; }
            . '$d/hook.sh'; platform_stop_competing_uis"

        [ "$status" -eq 0 ] || fail "$hook: $output"
        grep -qx guppyscreen "$d/lookups.log" || fail "$hook did not look guppyscreen up through helix_pids"
        grep -qx 999999 "$d/kills.log" || fail "$hook did not signal the guppyscreen helix_pids found"
    done
}
