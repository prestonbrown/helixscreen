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

@test "every hooks file defines all required functions" {
    local hooks func
    for hooks in $HOOK_FILES hooks-ad5x-forgex.sh; do
        for func in $REQUIRED_FUNCTIONS; do
            ( . "$HOOKS_DIR/$hooks"; type "$func" >/dev/null 2>&1 ) ||
                { echo "row: $hooks: no $func"; return 1; }
        done
    done
}

# ZMOD's TAR_CONFIG archiver collects /opt/config and nothing under /data, so a
# log elsewhere reaches no support bundle (#1249). helixscreen.log is the
# launcher redirect target of ghzserg's init script.
@test "zmod hook logs to a rotated file of its own under /opt/config" {
    run sh -c '
        . "$1/hooks-ad5m-zmod.sh"
        mkdir() { echo "mkdir $*"; }
        touch() { :; }
        platform_pre_start
        echo "dest=$HELIX_LOG_DEST file=$HELIX_LOG_FILE"
        echo "bytes=$HELIX_LOG_ROTATE_BYTES files=$HELIX_LOG_ROTATE_FILES"
    ' sh "$HOOKS_DIR"
    [ "$status" -eq 0 ]
    contains "mkdir -p /opt/config/mod_data/log" "$output"
    contains "dest=file file=/opt/config/" "$output"
    lacks "/helixscreen.log" "$output"
    contains "bytes=1048576 files=3" "$output"
}

# A mock server left running by a failed assertion would never exit.
MOCK_SERVER_PID=""
teardown() {
    [ -n "$MOCK_SERVER_PID" ] && kill "$MOCK_SERVER_PID" 2>/dev/null
    MOCK_SERVER_PID=""
    return 0
}

@test "k2 gate writes splash heartbeat and detects a ready Moonraker fast" {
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

INIT_SCRIPT="config/helixscreen.init"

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

@test "cc1 stop hook signals a running competing UI and waits, and does neither with none" {
    RUNNING_UI=guppyscreen run_cc1_stop_hook
    [ "$status" -eq 0 ]
    echo "$output" | grep -qx "killall guppyscreen"
    echo "$output" | grep -qx "sleep 1"
    RUNNING_UI=none run_cc1_stop_hook
    [ "$status" -eq 0 ]
    lacks "sleep" "$output"
    lacks "killall" "$output"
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

@test "bundled installer passes syntax check" {
    sh -n "$INSTALL_BUNDLE"
}

# A dead fb-http's PID may belong to another process by now; only a process
# whose cmdline names fb-http is signaled.
@test "stop_remote_screen clears a stale pidfile and fifo without signaling a stranger" {
    local d="$BATS_TEST_TMPDIR/rs" name pid
    mkdir -p "$d"
    sleep 30 &
    local stranger=$!
    for name in dead stranger; do
        pid=999999
        [ "$name" = dead ] || pid=$stranger
        echo "$pid" > "$d/rs.pid"
        mkfifo "$d/rs.pid.fifo"
        run sh -c '. "$1/hooks-snapmaker-u1.sh"; HELIX_REMOTE_SCREEN_PID="$2"; stop_remote_screen' sh "$HOOKS_DIR" "$d/rs.pid"
        [ "$status" -eq 0 ] && [ ! -e "$d/rs.pid" ] && [ ! -e "$d/rs.pid.fifo" ] ||
            { echo "row: $name: status $status, left $(ls "$d")"; kill "$stranger"; return 1; }
    done
    kill -0 "$stranger" || fail "the unrelated process was signaled"
    kill "$stranger"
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

@test "start_remote_screen filters fb-http into the launcher log, replacing a stale fifo" {
    run timeout 20 sh -c '
        stubdir="$2"
        mkdir -p "$stubdir"
        # Runs the daemon command in the foreground, as -b would in the background.
        printf "%s\n" "#!/bin/sh" "while [ \$# -gt 0 ] && [ \"\$1\" != -- ]; do shift; done" \
            "shift; exec /bin/sh \"\$@\"" > "$stubdir/start-stop-daemon"
        chmod +x "$stubdir/start-stop-daemon"
        PATH="$stubdir:$PATH"
        . "$1/hooks-snapmaker-u1.sh"
        _remote_screen_enabled() { return 0; }
        f="$stubdir/fb-http.py"
        printf "%s\n" "print(\"[20:00:00] Snapshot: 99 bytes\", flush=True)" \
            "print(\"[20:00:01] Touch error: [Errno 19] No such device\", flush=True)" > "$f"
        HELIX_FB_HTTP="$f"
        HELIX_REMOTE_SCREEN_PID="$stubdir/rs.pid"
        mkfifo "$stubdir/rs.pid.fifo"
        LOGFILE="$stubdir/launcher.log"
        start_remote_screen >/dev/null
        wait
        cat "$LOGFILE"
    ' sh "$HOOKS_DIR" "$BATS_TEST_TMPDIR/stub"
    [ "$status" -eq 0 ]
    contains "[fb-http] Touch error: [Errno 19] No such device" "$output"
    lacks "Snapshot" "$output"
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

@test "backend probe passes DRM flags only to an fb-http that advertises --backend" {
    local f="$BATS_TEST_TMPDIR/fb-http.py" flag want
    while IFS='|' read -r flag want; do
        printf '    parser.add_argument("%s")\n' "$flag" > "$f"
        run sh -c '. "$1/hooks-snapmaker-u1.sh"; HELIX_FB_HTTP="$2"; _remote_screen_backend_args' sh "$HOOKS_DIR" "$f"
        [ "$status" -eq 0 ] && [ "$output" = "$want" ] || { echo "row: $flag: '$output'"; return 1; }
    done <<'ROWS'
--backend|--backend drm --drm-device /dev/dri/card0 --drm-wait 60
--fb|
ROWS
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

@test "ad5m-forgex inside the chroot waits for Moonraker unless Forge-X disabled it" {
    _forgex_wait_in_chroot 0
    [ "$status" -eq 0 ] || fail "wait failed: $output"
    contains "Moonraker ready" "$output"
    grep -q 'localhost:7125/server/info' "$BATS_TEST_TMPDIR/wait/wget.calls" || fail "Moonraker never polled"

    rm "$BATS_TEST_TMPDIR/wait/wget.calls"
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
