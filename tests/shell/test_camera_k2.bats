#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for the K2 ustreamer camera installer module (camera.sh).
# Covers: platform gating, the detect-first no-stomp guard, the procd init
# install, sysv-chmod disable recording of stock WebRTC, webcam backup, LAN-IP
# detection, idempotent re-install, and the uninstall teardown.
#
# Moonraker is mocked at the Python layer: $MOONRAKER_URL points at a local
# fake HTTP server (started per-test when needed). The stock WebRTC init scripts
# and ustreamer init are mocked as plain files in a temp /etc/init.d.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers
    skip_line_tracking

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config" "$INSTALL_DIR/bin"
    export DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"
    export WEBCAM_BACKUP="$INSTALL_DIR/config/.webcams_backup.json"
    export CAMERA_MARKER="$INSTALL_DIR/config/.camera_migrated"

    # Fake init.d / rc.d so the installer's chmod/stop/enable/cp hit temp files,
    # not the host. camera.sh honors these env overrides (resolved per-call).
    export HELIX_INITD_DIR="$BATS_TEST_TMPDIR/etc/init.d"
    export HELIX_RCD_DIR="$BATS_TEST_TMPDIR/etc/rc.d"
    export FAKE_INITD="$HELIX_INITD_DIR"
    mkdir -p "$HELIX_INITD_DIR" "$HELIX_RCD_DIR"

    SUDO=""
    export SUDO

    HELIX_INSTALL_DIRS="$INSTALL_DIR"

    # Default: Moonraker unreachable (port nobody listens on) so install can run
    # the device/service path without needing a live server. Tests that exercise
    # webcam migration override this with start_fake_moonraker.
    export MOONRAKER_URL="http://127.0.0.1:1"

    # Skip the multi-second ustreamer listen wait (no real daemon in tests).
    export HELIX_USTREAMER_PROBE_TRIES=1

    # Ship the real procd init source into INSTALL_DIR/config so the install
    # path exercises the actual cp (as it would on-device from the bundle).
    cp "$WORKTREE_ROOT/config/helixscreen-ustreamer-k2.sh" \
        "$INSTALL_DIR/config/helixscreen-ustreamer-k2.sh"

    # Reset source guards and source the module + the framework bits it needs.
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_COMPETING_UIS_SOURCED _HELIX_CAMERA_SOURCED \
        _HELIX_PRINT_CONF_SOURCED _HELIX_MOONRAKER_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/helix_print_conf.sh"  # installer_moonraker_url's
    . "$WORKTREE_ROOT/scripts/lib/installer/moonraker.sh"         # installer_moonraker_url, restart_moonraker
    . "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh"  # record_disabled_service
    . "$WORKTREE_ROOT/scripts/lib/installer/camera.sh"

    # The Moonraker config the module reads is the test's own, never the host's.
    running_moonraker_conf() { printf '%s' "${TEST_MOONRAKER_CONF:-$BATS_TEST_TMPDIR/no-moonraker.conf}"; }
    running_moonraker_root() { :; }

    # Stub killall (not present / would hit host processes).
    killall() { :; }
    export -f killall

    # Point the module's init paths at our fakes by overriding the constants and
    # using a tiny init-dispatch shim. We can't easily redirect /etc/init.d, so
    # we override the helper functions that touch it via wrappers below.
}

# Create a fake stock WebRTC init script that records its invocations.
make_fake_webrtc() {
    local name="$1"
    local path="$FAKE_INITD/$name"
    cat > "$path" <<EOF
#!/bin/sh
echo "\$1" >> "$BATS_TEST_TMPDIR/${name}.calls"
exit 0
EOF
    chmod +x "$path"
    echo "$path"
}

# Start a fake Moonraker that serves a webcam list and records POST/DELETE.
# Writes the chosen port into MOONRAKER_URL. Body file at $BATS_TEST_TMPDIR/mr.
start_fake_moonraker() {
    local cams_json="$1"   # JSON array string for result.webcams
    local statefile="$BATS_TEST_TMPDIR/mr_state.json"
    printf '%s' "$cams_json" > "$statefile"
    export MR_REQUESTS="$BATS_TEST_TMPDIR/mr_requests.log"
    : > "$MR_REQUESTS"

    python3 - "$statefile" "$MR_REQUESTS" "$BATS_TEST_TMPDIR/mr_port" <<'PYEOF' &
import json, sys, http.server, threading
state_path, req_log, port_file = sys.argv[1], sys.argv[2], sys.argv[3]

class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def _send(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def do_GET(self):
        with open(req_log, 'a') as f: f.write('GET %s\n' % self.path)
        if self.path.startswith('/server/webcams/list'):
            with open(state_path) as f: cams = json.load(f)
            return self._send({'result': {'webcams': cams}})
        self._send({'result': {}})
    def do_POST(self):
        n = int(self.headers.get('Content-Length', 0))
        body = self.rfile.read(n).decode() if n else ''
        with open(req_log, 'a') as f: f.write('POST %s %s\n' % (self.path, body))
        self._send({'result': {}})
    def do_DELETE(self):
        with open(req_log, 'a') as f: f.write('DELETE %s\n' % self.path)
        self._send({'result': {}})

srv = http.server.HTTPServer(('127.0.0.1', 0), H)
with open(port_file, 'w') as f: f.write(str(srv.server_address[1]))
srv.serve_forever()
PYEOF
    FAKE_MR_PID=$!
    export FAKE_MR_PID
    # Wait up to 2s for the port file.
    local i
    for i in $(seq 1 40); do
        [ -s "$BATS_TEST_TMPDIR/mr_port" ] && break
        sleep 0.05
    done
    export MOONRAKER_URL="http://127.0.0.1:$(cat "$BATS_TEST_TMPDIR/mr_port")"
}

teardown() {
    [ -n "${FAKE_MR_PID:-}" ] && kill "$FAKE_MR_PID" 2>/dev/null || true
}

# Platform gating

@test "install_camera_k2: no-op on non-k2 platform" {
    run install_camera_k2 "pi"
    [ "$status" -eq 0 ]
    [ ! -f "$DISABLED_SERVICES_FILE" ]
    [ ! -f "$WEBCAM_BACKUP" ]
}

# LAN IP detection

@test "detect_lan_ip: falls back to default-route iface inet address" {
    mock_command_script "ip" 'case "$1 $2" in
        "route get") exit 0;;  # no src field
        "route 2>/dev/null"|"route ") : ;;
    esac
    case "$*" in
        "route get 1.1.1.1") echo "broken output no src";;
        "route") echo "default via 192.168.30.1 dev wlan0";;
        "-4 addr show wlan0") echo "    inet 192.168.30.193/24 brd 192.168.30.255 scope global wlan0";;
        *) exit 0;;
    esac'
    run detect_lan_ip
    [ "$status" -eq 0 ]
    [ "$output" = "192.168.30.193" ]
}

# Full install against a fake Moonraker (no real /etc/init.d): exercises the
# webcam migration + backup + marker. The /etc/init.d/ustreamer steps will
# no-op (no rc.common), which is fine — we assert the moonraker-facing reversal
# state, which is the load-bearing part.

@test "install: full path installs init, disables webrtc, migrates webcams" {
    skip_if_no_python
    start_fake_moonraker '[{"name":"Default","service":"iframe","stream_url":"http://k2/webrtc"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    # Stock WebRTC init scripts present so the device-freeing step engages.
    local w1 w2
    w1=$(make_fake_webrtc webrtc)
    w2=$(make_fake_webrtc webrtc_local)
    # Provide a LAN IP deterministically.
    mock_command_script "ip" 'case "$*" in
        "route get 1.1.1.1") echo "1.1.1.1 dev eth0 src 192.168.1.74";;
        *) exit 0;;
    esac'
    # Force the nginx /webcam/ proxy probe to fail so this test deterministically
    # exercises the absolute-LAN-IP fallback (no real nginx on :4408 in CI, but
    # pin it so a stray listener can't flip us to the relative path). The relative
    # path has its own test below.
    _k2_webcam_proxy_serves() { return 1; }
    stage_timelapse_conf '[timelapse]\n'

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    refute grep -q '^snapshoturl' "$TIMELAPSE_CONF"

    # The procd ustreamer init was installed + executable.
    [ -x "$HELIX_INITD_DIR/ustreamer" ]

    # Stock WebRTC was stopped, chmod a-x'd, and recorded for reversal.
    [ ! -x "$w1" ]
    [ ! -x "$w2" ]
    grep -q "sysv-chmod:$w1" "$DISABLED_SERVICES_FILE"
    grep -q "sysv-chmod:$w2" "$DISABLED_SERVICES_FILE"

    # Backup of the stock Default webcam was recorded once + marker dropped.
    [ -f "$WEBCAM_BACKUP" ]
    grep -q '"Default"' "$WEBCAM_BACKUP"
    [ -f "$CAMERA_MARKER" ]

    # Moonraker saw a DELETE of Default and a POST registering our ustreamer cam.
    # Registered as plain mjpegstreamer -- not ustreamer (no renderer in
    # fluidd/mainsail) and not mjpegstreamer-adaptive (one HTTP request per
    # frame). See the service-type note in camera.sh.
    grep -q 'DELETE /server/webcams/item?name=Default' "$MR_REQUESTS"
    grep -q 'POST /server/webcams/item' "$MR_REQUESTS"
    grep -q 'http://192.168.1.74:8080/stream' "$MR_REQUESTS"
    grep -q '"service": "mjpegstreamer"' "$MR_REQUESTS"
}

@test "install: registers a RELATIVE webcam URL when the nginx /webcam/ proxy serves" {
    skip_if_no_python
    start_fake_moonraker '[{"name":"Default","service":"iframe","stream_url":"http://k2/webrtc"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    # A stock-nginx K2: the /webcam/ proxy serves an image. detect_lan_ip must NOT
    # be consulted — the relative URL is subnet/DHCP-agnostic. Fail the mock 'ip' if
    # it's called so a regression back to the absolute path is caught here.
    _k2_webcam_proxy_serves() { return 0; }
    mock_command_script "ip" 'echo "UNEXPECTED_IP_LOOKUP" >&2; exit 1'
    stage_timelapse_conf '[timelapse]\n'

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]

    # Relative stream/snapshot URLs registered (immune to IP churn), and NOT an
    # absolute http://<ip>:8080 URL.
    grep -q 'POST /server/webcams/item' "$MR_REQUESTS"
    grep -q '/webcam/?action=stream' "$MR_REQUESTS"
    grep -q '/webcam/?action=snapshot' "$MR_REQUESTS"
    refute grep -q 'http://[0-9].*:8080/stream' "$MR_REQUESTS"
    # mjpegstreamer-adaptive fetches one HTTP request per frame, which filled the
    # K2's tmpfs access log; plain mjpegstreamer is one multipart connection.
    grep -q '"service": "mjpegstreamer"' "$MR_REQUESTS"
    refute grep -q 'mjpegstreamer-adaptive' "$MR_REQUESTS"
    grep -qx "snapshoturl: $K2_PROXY_SNAPSHOT_URL" "$TIMELAPSE_CONF"
}

@test "install: a re-run keeps the webcam backup and records each disable once" {
    skip_if_no_python
    start_fake_moonraker '[{"name":"Default","service":"iframe","stream_url":"http://k2/webrtc"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    local w1 w2
    w1=$(make_fake_webrtc webrtc)
    w2=$(make_fake_webrtc webrtc_local)
    mock_command_script "ip" 'case "$*" in
        "route get 1.1.1.1") echo "1.1.1.1 dev eth0 src 192.168.1.74";;
        *) exit 0;;
    esac'

    install_camera_k2 "k2"
    cp "$WEBCAM_BACKUP" "$BATS_TEST_TMPDIR/backup1"

    # Moonraker now reports our cam, and the stock backup stays as it was.
    printf '%s' '[{"name":"HelixScreen Camera","service":"ustreamer","stream_url":"http://192.168.1.74:8080/stream"}]' > "$BATS_TEST_TMPDIR/mr_state.json"
    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    diff "$BATS_TEST_TMPDIR/backup1" "$WEBCAM_BACKUP"
    # Anchored: "webrtc" is a prefix of "webrtc_local".
    [ "$(grep -c "sysv-chmod:$w1\$" "$DISABLED_SERVICES_FILE")" -eq 1 ]
    [ "$(grep -c "sysv-chmod:$w2\$" "$DISABLED_SERVICES_FILE")" -eq 1 ]
}

# Uninstall teardown

@test "uninstall: removes ustreamer binary and restores webcams from backup" {
    skip_if_no_python
    # Simulate a prior install: binary present, marker + backup present.
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    printf '%s' '[{"name":"Default","service":"iframe","stream_url":"http://k2/webrtc"}]' > "$WEBCAM_BACKUP"
    touch "$CAMERA_MARKER"
    start_fake_moonraker '[{"name":"HelixScreen Camera","service":"ustreamer"}]'

    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]

    # Binary gone.
    [ ! -f "$INSTALL_DIR/bin/ustreamer" ]
    # Our entry deleted, stock Default re-POSTed.
    grep -q 'DELETE /server/webcams/item?name=HelixScreen%20Camera' "$MR_REQUESTS"
    grep -q 'POST /server/webcams/item' "$MR_REQUESTS"
    grep -q '"name": "Default"' "$MR_REQUESTS"
    # Marker + backup cleaned up.
    [ ! -f "$CAMERA_MARKER" ]
    [ ! -f "$WEBCAM_BACKUP" ]
}

@test "uninstall: no marker means webcams are left alone" {
    skip_if_no_python
    rm -f "$CAMERA_MARKER" "$WEBCAM_BACKUP"
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    start_fake_moonraker '[]'

    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]
    [ ! -f "$INSTALL_DIR/bin/ustreamer" ]
    # No webcam REST calls when there was no migration marker.
    [ ! -s "$MR_REQUESTS" ] || ! grep -q 'webcams/item' "$MR_REQUESTS"
}

# K2-Camera-main community mod: detection + reversible conflict resolution

@test "_detect_k2_camera_mod: either the mod source dir or the Moonraker backup" {
    local made want got
    while read -r made want; do
        export HELIX_K2CAM_DIR="$BATS_TEST_TMPDIR/$made/K2-Camera-main"
        export HELIX_K2CAM_MR_BACKUP="$BATS_TEST_TMPDIR/$made/moonraker_backup"
        mkdir -p "$BATS_TEST_TMPDIR/$made/$made"
        run _detect_k2_camera_mod
        [ "$status" -eq "$want" ] || fail "$made: status $status, want $want"
    done <<'EOF'
K2-Camera-main 0
moonraker_backup 0
nothing 1
EOF
}

# The K2's Moonraker as restart_moonraker finds it: an init script in the
# fake init.d and a systemctl, each touching $BATS_TEST_TMPDIR/mr_restarted,
# which nothing may run, and Moonraker's HTTP API (mock_moonraker_http),
# logging every request to $BATS_TEST_TMPDIR/mr-http/log.
stage_moonraker_restart() {
    mock_command_script "systemctl" "touch '$BATS_TEST_TMPDIR/mr_restarted'"
    printf '#!/bin/sh\ntouch "%s"\n' "$BATS_TEST_TMPDIR/mr_restarted" > "$HELIX_INITD_DIR/moonraker"
    chmod +x "$HELIX_INITD_DIR/moonraker"
    mock_moonraker_http "$BATS_TEST_TMPDIR/mr-http"
}

@test "K2-Camera-main: install comments its [webcam Default] once, uninstall restores it" {
    # Moonraker is asked to restart itself; no service manager is touched.
    stage_moonraker_restart
    export HELIX_K2CAM_DIR="$BATS_TEST_TMPDIR/K2-Camera-main"
    export HELIX_K2CAM_MR_BACKUP="$BATS_TEST_TMPDIR/moonraker_backup_absent"
    mkdir -p "$HELIX_K2CAM_DIR"
    export HELIX_K2CAM_MR_DIR="$BATS_TEST_TMPDIR/usr/share/moonraker"
    mkdir -p "$HELIX_K2CAM_MR_DIR"
    local conf="$HELIX_K2CAM_MR_DIR/moonraker.conf"
    printf '%s\n' '[server]' 'host: 0.0.0.0' '' '[webcam Default]' 'service: iframe' \
        'stream_url: /camera.html' 'snapshot_url: /snapshot.html' '' '[authorization]' 'trusted_clients:' > "$conf"
    cp "$conf" "$BATS_TEST_TMPDIR/conf.orig"
    restarted_itself() {
        grep -q "^POST $MOONRAKER_URL/server/restart\$" "$BATS_TEST_TMPDIR/mr-http/log" ||
            fail "Moonraker was not asked to restart itself"
        [ ! -f "$BATS_TEST_TMPDIR/mr_restarted" ] || fail "a service manager was run"
    }

    # No ustreamer binary: install stops early, after the k2cam step.
    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    restarted_itself
    local line
    for line in '[webcam Default]' 'service: iframe' 'stream_url: /camera.html' 'snapshot_url: /snapshot.html'; do
        grep -qxF "#helix-k2cam-disabled# $line" "$conf" || fail "not commented: $line"
    done
    [ "$(grep -c '^#helix-k2cam-disabled#' "$conf")" -eq 4 ]

    _disable_k2cam_webcam
    [ "$(grep -c '^#helix-k2cam-disabled#' "$conf")" -eq 4 ]
    [ "$(grep -cF "$conf" "$(_k2cam_marker_file)")" -eq 1 ]

    rm -f "$BATS_TEST_TMPDIR/mr-http/log"
    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]
    restarted_itself
    diff "$BATS_TEST_TMPDIR/conf.orig" "$conf"
    [ ! -f "$(_k2cam_marker_file)" ]
}

# Upgrade migration: ownership-aware no-stomp + init-script convergence

@test "install: upgrade re-registers OUR stale ustreamer cam as mjpegstreamer" {
    skip_if_no_python
    # Pre-existing install where our webcam is registered with the STALE service
    # type (ustreamer). It counts as "usable", but it's ours — install must NOT
    # early-return; it must fall through and re-register with the corrected type.
    start_fake_moonraker '[{"name":"HelixScreen Camera","service":"ustreamer","stream_url":"http://192.168.1.74:8080/stream"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    mock_command_script "ip" 'case "$*" in
        "route get 1.1.1.1") echo "1.1.1.1 dev eth0 src 192.168.1.74";;
        *) exit 0;;
    esac'

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]

    # Did NOT early-return: a POST re-registering the corrected service type fired.
    grep -q 'POST /server/webcams/item' "$MR_REQUESTS"
    grep -q '"service": "mjpegstreamer"' "$MR_REQUESTS"
}

@test "install: leaves a usable THIRD-PARTY camera untouched (early-return)" {
    skip_if_no_python
    # Usable cam that is NOT ours — install must early-return and touch nothing.
    start_fake_moonraker '[{"name":"My Cam","service":"mjpegstreamer","stream_url":"http://x/stream"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    # No webcam REST mutation (only the GETs from the two detect probes).
    refute grep -q 'POST /server/webcams/item' "$MR_REQUESTS"
    refute grep -q 'DELETE /server/webcams/item' "$MR_REQUESTS"
    # No install side effects.
    [ ! -f "$DISABLED_SERVICES_FILE" ]
    [ ! -f "$WEBCAM_BACKUP" ]
    [ ! -f "$CAMERA_MARKER" ]
    [ ! -f "$HELIX_INITD_DIR/ustreamer" ]
}

@test "install: leaves a k2-improvements Creality WebRTC camera running and says why" {
    skip_if_no_python
    # k2-improvements' patched Fluidd plays Creality's own WebRTC stream; taking
    # the camera device would leave its webcam entry pointing at a dead server.
    start_fake_moonraker '[{"name":"Front","service":"webrtc-crealityk2rtc","stream_url":"http://10.0.0.5:8000/"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    make_fake_webrtc webrtc >/dev/null

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    contains "webrtc-crealityk2rtc" "$output"
    contains "re-run" "$output"
    refute grep -q 'POST /server/webcams/item' "$MR_REQUESTS"
    refute grep -q 'DELETE /server/webcams/item' "$MR_REQUESTS"
    [ ! -f "$DISABLED_SERVICES_FILE" ]
    [ ! -f "$HELIX_INITD_DIR/ustreamer" ]
    [ -x "$FAKE_INITD/webrtc" ]
}

@test "install: converges OUR camera even when a Creality WebRTC entry is also present" {
    skip_if_no_python
    # A box that already ran our takeover keeps it on upgrade.
    start_fake_moonraker '[{"name":"Front","service":"webrtc-crealityk2rtc","stream_url":"http://10.0.0.5:8000/"},{"name":"HelixScreen Camera","service":"mjpegstreamer","stream_url":"/webcam/?action=stream"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    [ -f "$HELIX_INITD_DIR/ustreamer" ]
}

@test "install: init script is overwritten when an existing one differs" {
    skip_if_no_python
    start_fake_moonraker '[{"name":"Default","service":"iframe","stream_url":"http://k2/webrtc"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    mock_command_script "ip" 'case "$*" in
        "route get 1.1.1.1") echo "1.1.1.1 dev eth0 src 192.168.1.74";;
        *) exit 0;;
    esac'

    # Stale init script on disk whose content differs from the bundled source.
    printf '#!/bin/sh\n# OLD STALE VERSION\n' > "$HELIX_INITD_DIR/ustreamer"
    chmod +x "$HELIX_INITD_DIR/ustreamer"

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]

    # It matches the bundled source except for the templated binary path.
    ! grep -q 'OLD STALE VERSION' "$HELIX_INITD_DIR/ustreamer"
    grep -q "^USTREAMER_BIN=\"$INSTALL_DIR/bin/ustreamer\"$" "$HELIX_INITD_DIR/ustreamer"
    diff <(grep -v '^USTREAMER_BIN=' "$INSTALL_DIR/config/helixscreen-ustreamer-k2.sh") \
         <(grep -v '^USTREAMER_BIN=' "$HELIX_INITD_DIR/ustreamer")
}

# nginx /webcam/ access-log suppression
#
# We register the camera through the K2's stock nginx /webcam/ proxy (for DHCP
# lease immunity), so every frame a client pulls is logged to fluidd-access.log
# on the /tmp tmpfs. The K2 ships no logrotate; Fluidd polling snapshots at ~5/s
# fills the 244 MB tmpfs in about two days, and Moonraker's upload temp file
# lives on that same tmpfs -- so uploads then die mid-stream with ENOSPC, which
# the client sees as "connection reset by peer". We suppress logging for exactly
# the traffic we caused, reversibly.

# A stock-shaped K2 nginx.conf with the /webcam/ proxy block. Sets and exports
# HELIX_NGINX_CONF in the CALLER's shell -- do NOT call this via command
# substitution, which would run the export in a subshell and leave the module
# pointed at the host's real /etc/nginx/nginx.conf.
make_fake_nginx_conf() {
    local path="$BATS_TEST_TMPDIR/etc/nginx/nginx.conf"
    mkdir -p "$(dirname "$path")"
    cat > "$path" <<'EOF'
http {
    server {
        listen 4408 default_server;

        access_log /var/log/nginx/fluidd-access.log;
        error_log /var/log/nginx/fluidd-error.log;

        location /webcam/ {
            proxy_pass http://mjpgstreamer1/;
        }

        location /webcam2/ {
            proxy_pass http://mjpgstreamer2/;
        }
    }
}
EOF
    export HELIX_NGINX_CONF="$path"
}

# Stub the nginx binary + init script so validate/reload hit temp state.
# verdict: "ok" (nginx -t passes) or "fail" (nginx -t rejects the config).
stub_nginx() {
    local verdict="${1:-ok}"
    export NGINX_T_LOG="$BATS_TEST_TMPDIR/nginx-t.log"
    export NGINX_VERDICT="$verdict"
    nginx() {
        if [ "$1" = "-t" ]; then
            echo "nginx -t" >> "$NGINX_T_LOG"
            [ "$NGINX_VERDICT" = "ok" ] && return 0
            echo "nginx: configuration file test failed" >&2
            return 1
        fi
        return 0
    }
    export -f nginx

    cat > "$HELIX_INITD_DIR/nginx" <<EOF
#!/bin/sh
echo "\$1" >> "$BATS_TEST_TMPDIR/nginx.calls"
exit 0
EOF
    chmod +x "$HELIX_INITD_DIR/nginx"
}

@test "nginx /webcam/: install adds both directives once, uninstall restores the file" {
    require_gnu_sed
    make_fake_nginx_conf; local conf="$HELIX_NGINX_CONF"
    cp "$conf" "$BATS_TEST_TMPDIR/nginx.orig"
    stub_nginx ok
    touch "$INSTALL_DIR/bin/ustreamer"
    chmod +x "$INSTALL_DIR/bin/ustreamer"

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    # access_log off alone is not enough: without proxy_buffering off, nginx
    # buffers the endless MJPEG stream to a temp file on the same tmpfs.
    run awk '/location \/webcam\/ \{/,/\}/' "$conf"
    contains "access_log off;" "$output"
    contains "proxy_buffering off;" "$output"
    # Only our block: the server-level log and /webcam2/ are untouched.
    [ "$(grep -c 'helix-managed' "$conf")" -eq 2 ]
    grep -q "access_log /var/log/nginx/fluidd-access.log;" "$conf"
    run awk '/location \/webcam2\/ \{/,/\}/' "$conf"
    lacks "access_log off;" "$output"
    [ -f "$INSTALL_DIR/config/.nginx_webcam_accesslog" ]
    grep -q "nginx -t" "$NGINX_T_LOG"
    grep -q "reload" "$BATS_TEST_TMPDIR/nginx.calls"

    cp "$conf" "$BATS_TEST_TMPDIR/nginx.tuned"
    _tune_webcam_proxy_block
    diff "$BATS_TEST_TMPDIR/nginx.tuned" "$conf"

    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]
    diff "$BATS_TEST_TMPDIR/nginx.orig" "$conf"
    [ ! -f "$INSTALL_DIR/config/.nginx_webcam_accesslog" ]
}

@test "nginx: configs that are not ours to change are left alone" {
    stub_nginx ok
    local path="$BATS_TEST_TMPDIR/nginx.conf" fn config
    while IFS='|' read -r fn config; do
        rm -f "$path" "$BATS_TEST_TMPDIR/before"
        [ -z "$config" ] || { printf '%b\n' "$config" > "$path"; cp "$path" "$BATS_TEST_TMPDIR/before"; }
        export HELIX_NGINX_CONF="$path"
        run "$fn"
        [ "$status" -eq 0 ] && [ ! -f "$INSTALL_DIR/config/.nginx_webcam_accesslog" ] ||
            fail "$fn [$config]: status $status, or a marker was written"
        if [ -z "$config" ]; then
            [ ! -e "$path" ] || fail "$fn created $path"
        else
            diff "$BATS_TEST_TMPDIR/before" "$path" || fail "$fn changed [$config]"
        fi
    done <<'EOF'
_tune_webcam_proxy_block|
_tune_webcam_proxy_block|server {\n  location / {\n    root /srv;\n  }\n}
_tune_webcam_proxy_block|server {\n  location /webcam/ {\n    access_log off;\n    proxy_buffering off;\n    proxy_pass http://mjpgstreamer1/;\n  }\n}
_restore_webcam_proxy_block|server {\n  location /webcam/ {\n    proxy_pass http://mjpgstreamer1/;\n  }\n}
EOF
}

@test "restore: also strips lines left by the older accesslog-only installer" {
    require_gnu_sed
    local path="$BATS_TEST_TMPDIR/etc/nginx/nginx.conf"
    mkdir -p "$(dirname "$path")"
    cat > "$path" <<'EOF'
http {
    server {
        location /webcam/ {
            access_log off; # helix-managed-webcam-accesslog: camera frames would fill the tmpfs log
            proxy_pass http://mjpgstreamer1/;
        }
    }
}
EOF
    export HELIX_NGINX_CONF="$path"
    stub_nginx ok
    touch "$INSTALL_DIR/config/.nginx_webcam_accesslog"

    run _restore_webcam_proxy_block
    [ "$status" -eq 0 ]

    # The legacy tag is a superstring of the current one, so it is cleaned up too.
    refute grep -q 'helix-managed' "$path"
    refute grep -q 'access_log' "$path"
}

@test "suppress: adds only the missing directive when one is already present" {
    local path="$BATS_TEST_TMPDIR/etc/nginx/nginx.conf"
    mkdir -p "$(dirname "$path")"
    cat > "$path" <<'EOF'
http {
    server {
        location /webcam/ {
            access_log off;
            proxy_pass http://mjpgstreamer1/;
        }
    }
}
EOF
    export HELIX_NGINX_CONF="$path"
    stub_nginx ok

    run _tune_webcam_proxy_block
    [ "$status" -eq 0 ]

    # The user's own access_log line is left alone (not duplicated), and only
    # the missing proxy_buffering directive is added.
    [ "$(grep -c 'access_log' "$path")" -eq 1 ]
    [ "$(grep -c 'proxy_buffering off;' "$path")" -eq 1 ]
    [ "$(grep -c 'helix-managed' "$path")" -eq 1 ]
}

@test "suppress: rolls back and does not reload when nginx -t fails" {
    make_fake_nginx_conf; local conf="$HELIX_NGINX_CONF"
    local before; before="$(cat "$conf")"
    stub_nginx fail

    run _tune_webcam_proxy_block
    [ "$status" -ne 0 ]

    # Original config restored byte-for-byte; nginx never reloaded.
    [ "$(cat "$conf")" = "$before" ]
    [ ! -f "$BATS_TEST_TMPDIR/nginx.calls" ]
    [ ! -f "$INSTALL_DIR/config/.nginx_webcam_accesslog" ]
}

# Oversized access-log truncation (unwedge an already-affected box)

@test "truncate: only an access log over the threshold is emptied" {
    export HELIX_WEBCAM_LOG_MAX_BYTES=100000
    local size want got
    while read -r size want; do
        export HELIX_NGINX_ACCESS_LOG="$BATS_TEST_TMPDIR/access-$size.log"
        [ "$size" = absent ] || head -c "$size" /dev/zero > "$HELIX_NGINX_ACCESS_LOG"
        run _truncate_oversized_webcam_log
        got=absent
        [ ! -e "$HELIX_NGINX_ACCESS_LOG" ] || got=$(wc -c < "$HELIX_NGINX_ACCESS_LOG" | tr -d ' ')
        [ "$status" -eq 0 ] && [ "$got" = "$want" ] || fail "$size: status $status, left $got, want $want"
    done <<'EOF'
200000 0
5000 5000
absent absent
EOF
}

# Timelapse snapshot pin

# A moonraker.conf including helixscreen.conf, where the timelapse wizard puts
# [timelapse]. @1 is the body of helixscreen.conf.
stage_timelapse_conf() {
    local dir="$BATS_TEST_TMPDIR/mrconf"
    mkdir -p "$dir"
    printf '[server]\nhost: 0.0.0.0\n\n[include helixscreen.conf]\n' > "$dir/moonraker.conf"
    printf '%b' "$1" > "$dir/helixscreen.conf"
    export TEST_MOONRAKER_CONF="$dir/moonraker.conf"
    TIMELAPSE_CONF="$dir/helixscreen.conf"
    restart_moonraker() { echo restart >> "$BATS_TEST_TMPDIR/restarts"; }
}

restarts() { cat "$BATS_TEST_TMPDIR/restarts" 2>/dev/null | wc -l | tr -d ' '; }

@test "timelapse pin: an included [timelapse] is pinned once, and uninstall takes it out" {
    stage_timelapse_conf '# Timelapse - added by HelixScreen\n[timelapse]\n\n[update_manager timelapse]\ntype: git_repo\n'
    cp "$TIMELAPSE_CONF" "$BATS_TEST_TMPDIR/timelapse.orig"

    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"
    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"

    run awk '/^\[timelapse\]/ { s = 1; next } /^\[/ { s = 0 } s && /^snapshoturl/' "$TIMELAPSE_CONF"
    [ "$output" = "snapshoturl: http://127.0.0.1:4408/webcam/?action=snapshot" ]
    [ "$(restarts)" = 1 ]

    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]
    diff "$BATS_TEST_TMPDIR/timelapse.orig" "$TIMELAPSE_CONF"
    [ "$(restarts)" = 2 ]
}

@test "timelapse pin: where the user has chosen, or has no [timelapse], nothing changes" {
    local included earlier
    while IFS='|' read -r included earlier; do
        stage_timelapse_conf "$included"
        rm -f "$BATS_TEST_TMPDIR/restarts"
        [ -z "$earlier" ] || printf '%b' "$earlier" > "$TEST_MOONRAKER_CONF"
        cp "$TIMELAPSE_CONF" "$BATS_TEST_TMPDIR/before"

        _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"

        diff "$BATS_TEST_TMPDIR/before" "$TIMELAPSE_CONF" && [ "$(restarts)" = 0 ] ||
            fail "pinned over: $included $earlier"
    done <<'EOF'
[timelapse]\nsnapshoturl: http://localhost:8080/?action=snapshot\n|
[timelapse]\n|[timelapse]\nsnapshoturl: http://localhost:8080/?action=snapshot\n\n[include helixscreen.conf]\n
[timelapse]\nSnapshotURL: http://localhost:8080/?action=snapshot\n|
[timelapse]\ncamera: Nozzle Cam\n|
[update_manager helixscreen]\ntype: web\n|
EOF
}

@test "timelapse pin: a snapshoturl in another section does not count as the user's" {
    stage_timelapse_conf '[webcam cam]\nsnapshoturl: http://x/\n\n[timelapse]\n'

    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"

    grep -qx "snapshoturl: $K2_PROXY_SNAPSHOT_URL" "$TIMELAPSE_CONF"
}

@test "timelapse pin: [timelapse] in two files is pinned in one" {
    stage_timelapse_conf '[timelapse]\n'
    printf '[timelapse]\noutput_path: ~/timelapse/\n\n[include helixscreen.conf]\n' > "$TEST_MOONRAKER_CONF"

    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"

    [ "$(cat "$TEST_MOONRAKER_CONF" "$TIMELAPSE_CONF" | grep -c '^snapshoturl')" = 1 ]
    [ "$(restarts)" = 1 ]
}

@test "timelapse pin: a firmware mod's file is never written, the user's file is" {
    local mod="$BATS_TEST_TMPDIR/mod"
    mkdir -p "$mod"
    HOST_MOD_ROOT="$mod"

    stage_timelapse_conf '[timelapse]\n'
    printf '[timelapse]\noutput_path: ~/timelapse/\n\n[include %s]\n' "$TIMELAPSE_CONF" > "$mod/moonraker.conf"
    cp "$mod/moonraker.conf" "$BATS_TEST_TMPDIR/mod.before"
    export TEST_MOONRAKER_CONF="$mod/moonraker.conf"
    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"
    diff "$BATS_TEST_TMPDIR/mod.before" "$mod/moonraker.conf"
    grep -qx "snapshoturl: $K2_PROXY_SNAPSHOT_URL" "$TIMELAPSE_CONF"

    # [timelapse] only in the mod's file: nothing is written at all.
    rm -f "$BATS_TEST_TMPDIR/restarts"
    printf '[timelapse]\n' > "$mod/moonraker.conf"
    run _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"
    [ "$(cat "$mod/moonraker.conf")" = "[timelapse]" ]
    [ "$(restarts)" = 0 ]
    contains "firmware mod owns" "$output"
}

@test "uninstall: takes out a pin the setup wizard wrote" {
    # helixscreen.conf as the wizard writes it with a pin (add_timelapse_sections).
    stage_timelapse_conf '# Timelapse - added by HelixScreen\n[timelapse]\n# helixscreen: on-printer snapshot for timelapse\nsnapshoturl: http://127.0.0.1:4408/webcam/?action=snapshot\n\n[update_manager timelapse]\ntype: git_repo\n'

    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]

    refute grep -q 'snapshoturl' "$TIMELAPSE_CONF"
    grep -qx '\[timelapse\]' "$TIMELAPSE_CONF"
}

@test "install: a proxy that stopped serving takes an earlier pin back out" {
    skip_if_no_python
    start_fake_moonraker '[{"name":"Default","service":"iframe","stream_url":"http://k2/webrtc"}]'
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    mock_command_script "ip" 'case "$*" in
        "route get 1.1.1.1") echo "1.1.1.1 dev eth0 src 192.168.1.74";;
        *) exit 0;;
    esac'
    stage_timelapse_conf '[timelapse]\n'
    local before; before="$(cat "$TIMELAPSE_CONF")"
    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"
    _k2_webcam_proxy_serves() { return 1; }

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]

    [ "$(cat "$TIMELAPSE_CONF")" = "$before" ]
}

# Helpers

skip_if_no_python() {
    command -v python3 >/dev/null 2>&1 || skip "python3 not available"
}

# ustreamer launch wrapper

# Sources the init script with procd stubbed, captures the wrapper command, and
# runs it with stub killall/ustreamer. Echoes the wrapper's exit status.
_run_k2_wrapper() {
    local ustreamer_secs="$1" ustreamer_rc="$2"
    local d="$BATS_TEST_TMPDIR/wrap" ; mkdir -p "$d"
    printf '#!/bin/sh\nsleep %s\nexit %s\n' "$ustreamer_secs" "$ustreamer_rc" > "$d/ustreamer"
    printf '#!/bin/sh\necho kill >> "%s/killall.log"\nexit 1\n' "$d" > "$d/killall"
    chmod +x "$d/ustreamer" "$d/killall"
    sed -e "s|^USTREAMER_BIN=.*|USTREAMER_BIN=\"$d/ustreamer\"|" \
        -e 's|^RECLAIM_INTERVAL=.*|RECLAIM_INTERVAL="0.25"|' \
        "$WORKTREE_ROOT/config/helixscreen-ustreamer-k2.sh" > "$d/init.sh"
    sh -c '
        procd_open_instance() { :; }; procd_close_instance() { :; }
        procd_set_param() { [ "$1" = command ] && { shift; printf "%s\0" "$@" > "$0.cmd"; }; }
        . "$0"; start_service' "$d/init.sh"
    # The wrapper is the last NUL-separated argument of: /bin/sh -c <script>
    local script
    script="$(tr '\0' '\n' < "$d/init.sh.cmd" | sed '1,2d')"
    PATH="$d:$PATH" sh -c "$script"
}

@test "k2 ustreamer wrapper: keeps reclaiming the camera while ustreamer runs" {
    run _run_k2_wrapper 0.9 0
    [ "$status" -eq 0 ]
    # One kill before launch plus at least two in-loop kills over 0.9s at a 0.25s
    # interval.
    [ "$(wc -l < "$BATS_TEST_TMPDIR/wrap/killall.log")" -ge 3 ]
}

@test "k2 ustreamer wrapper: exits with ustreamer's status so procd respawns" {
    run _run_k2_wrapper 0.1 7
    [ "$status" -eq 7 ]
}
