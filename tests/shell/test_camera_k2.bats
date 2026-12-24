#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The K2 ustreamer camera module (camera.sh). Moonraker is a local fake HTTP
# server at $MOONRAKER_URL; init.d is a temp directory.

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

# LAN IP detection

@test "a non-k2 platform is a no-op" {
    run install_camera_k2 "pi"
    [ "$status" -eq 0 ]
    [ ! -f "$DISABLED_SERVICES_FILE" ]
    [ ! -f "$WEBCAM_BACKUP" ]
}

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

# The bundled binary, a LAN address, and Moonraker listing @1 (default: the
# stock WebRTC camera).
STOCK_CAMS='[{"name":"Default","service":"iframe","stream_url":"http://k2/webrtc"}]'
stage_k2() {
    skip_if_no_python
    start_fake_moonraker "${1:-$STOCK_CAMS}"
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    mock_command_script "ip" 'case "$*" in
        "route get 1.1.1.1") echo "1.1.1.1 dev eth0 src 192.168.1.74";;
        *) exit 0;;
    esac'
}

@test "install: installs init, disables webrtc, migrates webcams, and a re-run adds nothing" {
    stage_k2
    local w1 w2
    w1=$(make_fake_webrtc webrtc)
    w2=$(make_fake_webrtc webrtc_local)
    # A stale init script is replaced by the bundled one.
    printf '#!/bin/sh\n# OLD STALE VERSION\n' > "$HELIX_INITD_DIR/ustreamer"
    chmod +x "$HELIX_INITD_DIR/ustreamer"
    # No nginx /webcam/ proxy: the URL is the absolute LAN address.
    _k2_webcam_proxy_serves() { return 1; }
    stage_timelapse_conf '[timelapse]\n'

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    refute grep -q '^snapshoturl' "$TIMELAPSE_CONF"

    [ -x "$HELIX_INITD_DIR/ustreamer" ]
    grep -q "^USTREAMER_BIN=\"$INSTALL_DIR/bin/ustreamer\"$" "$HELIX_INITD_DIR/ustreamer"
    diff <(grep -v '^USTREAMER_BIN=' "$INSTALL_DIR/config/helixscreen-ustreamer-k2.sh") \
         <(grep -v '^USTREAMER_BIN=' "$HELIX_INITD_DIR/ustreamer")

    [ ! -x "$w1" ] || fail "webrtc still executable"
    [ ! -x "$w2" ] || fail "webrtc_local still executable"
    grep -q '"Default"' "$WEBCAM_BACKUP"
    [ -f "$CAMERA_MARKER" ]
    grep -q 'DELETE /server/webcams/item?name=Default' "$MR_REQUESTS"
    grep -q 'http://192.168.1.74:8080/stream' "$MR_REQUESTS"
    grep -q '"service": "mjpegstreamer"' "$MR_REQUESTS"

    # Moonraker now reports our camera; the stock backup stays as it was.
    cp "$WEBCAM_BACKUP" "$BATS_TEST_TMPDIR/backup1"
    printf '%s' '[{"name":"HelixScreen Camera","service":"ustreamer","stream_url":"http://192.168.1.74:8080/stream"}]' > "$BATS_TEST_TMPDIR/mr_state.json"
    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    diff "$BATS_TEST_TMPDIR/backup1" "$WEBCAM_BACKUP"
    # Anchored: "webrtc" is a prefix of "webrtc_local".
    [ "$(grep -c "sysv-chmod:$w1\$" "$DISABLED_SERVICES_FILE")" -eq 1 ]
    [ "$(grep -c "sysv-chmod:$w2\$" "$DISABLED_SERVICES_FILE")" -eq 1 ]
}

@test "install: registers a RELATIVE webcam URL when the nginx /webcam/ proxy serves" {
    stage_k2
    # The relative URL ignores DHCP churn, so no address is looked up.
    _k2_webcam_proxy_serves() { return 0; }
    mock_command_script "ip" 'echo "UNEXPECTED_IP_LOOKUP" >&2; exit 1'
    stage_timelapse_conf '[timelapse]\n'

    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    grep -q '/webcam/?action=stream' "$MR_REQUESTS"
    grep -q '/webcam/?action=snapshot' "$MR_REQUESTS"
    refute grep -q 'http://[0-9].*:8080/stream' "$MR_REQUESTS"
    # adaptive fetches one request per frame, which fills the K2's tmpfs log.
    grep -q '"service": "mjpegstreamer"' "$MR_REQUESTS"
    refute grep -q 'mjpegstreamer-adaptive' "$MR_REQUESTS"
    grep -qx "snapshoturl: $K2_PROXY_SNAPSHOT_URL" "$TIMELAPSE_CONF"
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

    # With no migration marker, no webcam is touched.
    printf '#!/bin/sh\n' > "$INSTALL_DIR/bin/ustreamer"; chmod +x "$INSTALL_DIR/bin/ustreamer"
    : > "$MR_REQUESTS"
    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]
    [ ! -f "$INSTALL_DIR/bin/ustreamer" ]
    refute grep -q 'webcams/item' "$MR_REQUESTS"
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

# Ownership: a usable camera that is not ours is never stomped.

@test "install: leaves a usable third-party or Creality WebRTC camera alone" {
    stage_k2
    local w name service
    w=$(make_fake_webrtc webrtc)
    while read -r name service; do
        printf '[{"name":"%s","service":"%s","stream_url":"http://x/stream"}]' "$name" "$service" \
            > "$BATS_TEST_TMPDIR/mr_state.json"
        run install_camera_k2 "k2"
        [ "$status" -eq 0 ] || fail "$service: status $status"
        refute grep -q 'webcams/item' "$MR_REQUESTS"
        [ ! -f "$DISABLED_SERVICES_FILE" ] && [ ! -f "$WEBCAM_BACKUP" ] && [ ! -f "$CAMERA_MARKER" ] &&
            [ ! -f "$HELIX_INITD_DIR/ustreamer" ] && [ -x "$w" ] || fail "$service: install side effects"
    done <<'EOF'
MyCam mjpegstreamer
Front webrtc-crealityk2rtc
EOF
    # The Creality case tells the user why and how to proceed.
    contains "webrtc-crealityk2rtc" "$output"
    contains "re-run" "$output"
}

@test "install: converges OUR stale ustreamer camera, even beside a Creality WebRTC entry" {
    stage_k2 '[{"name":"Front","service":"webrtc-crealityk2rtc","stream_url":"http://10.0.0.5:8000/"},{"name":"HelixScreen Camera","service":"ustreamer","stream_url":"http://192.168.1.74:8080/stream"}]'
    run install_camera_k2 "k2"
    [ "$status" -eq 0 ]
    grep -q '"service": "mjpegstreamer"' "$MR_REQUESTS"
    [ -f "$HELIX_INITD_DIR/ustreamer" ]
}

# nginx /webcam/ access-log suppression: the camera goes through the K2's stock
# proxy, whose per-frame access log fills the /tmp tmpfs that Moonraker uploads
# into.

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

# One /webcam/ block holding @1 above the proxy_pass.
write_webcam_conf() {
    export HELIX_NGINX_CONF="$BATS_TEST_TMPDIR/nginx-one.conf"
    printf 'http {\n  server {\n    location /webcam/ {\n      %s\n      proxy_pass http://mjpgstreamer1/;\n    }\n  }\n}\n' \
        "$1" > "$HELIX_NGINX_CONF"
}

@test "suppress: adds only the missing directive, and restore strips the older installer's line" {
    stub_nginx ok
    write_webcam_conf 'access_log off;'
    run _tune_webcam_proxy_block
    [ "$status" -eq 0 ]
    [ "$(grep -c 'access_log' "$HELIX_NGINX_CONF")" -eq 1 ]
    [ "$(grep -c 'proxy_buffering off;' "$HELIX_NGINX_CONF")" -eq 1 ]
    [ "$(grep -c 'helix-managed' "$HELIX_NGINX_CONF")" -eq 1 ]

    require_gnu_sed
    write_webcam_conf 'access_log off; # helix-managed-webcam-accesslog: camera frames would fill the tmpfs log'
    touch "$INSTALL_DIR/config/.nginx_webcam_accesslog"
    run _restore_webcam_proxy_block
    [ "$status" -eq 0 ]
    refute grep -q 'helix-managed\|access_log' "$HELIX_NGINX_CONF"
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
    # A second pin, and a second file declaring [timelapse], add nothing.
    printf '[timelapse]\noutput_path: ~/timelapse/\n\n[include helixscreen.conf]\n' > "$TEST_MOONRAKER_CONF"
    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"
    refute grep -q '^snapshoturl' "$TEST_MOONRAKER_CONF"

    run awk '/^\[timelapse\]/ { s = 1; next } /^\[/ { s = 0 } s && /^snapshoturl/' "$TIMELAPSE_CONF"
    [ "$output" = "snapshoturl: http://127.0.0.1:4408/webcam/?action=snapshot" ]
    [ "$(restarts)" = 1 ]

    run uninstall_camera_k2 "k2"
    [ "$status" -eq 0 ]
    diff "$BATS_TEST_TMPDIR/timelapse.orig" "$TIMELAPSE_CONF"
    [ "$(restarts)" = 2 ]

    # A pin the setup wizard wrote itself comes out too, and a snapshoturl in
    # another section is not the user's choice of timelapse camera.
    stage_timelapse_conf '[timelapse]\n# helixscreen: on-printer snapshot for timelapse\nsnapshoturl: http://127.0.0.1:4408/webcam/?action=snapshot\n'
    run uninstall_camera_k2 "k2"
    refute grep -q 'snapshoturl' "$TIMELAPSE_CONF"
    stage_timelapse_conf '[webcam cam]\nsnapshoturl: http://x/\n\n[timelapse]\n'
    _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"
    grep -qx "snapshoturl: $K2_PROXY_SNAPSHOT_URL" "$TIMELAPSE_CONF"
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

@test "install: a proxy that stopped serving takes an earlier pin back out" {
    stage_k2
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

@test "k2 ustreamer wrapper: reclaims the camera while it runs, and exits with ustreamer's status" {
    run _run_k2_wrapper 0.9 7
    [ "$status" -eq 7 ]
    # One kill before launch plus at least two in-loop kills at a 0.25s interval.
    [ "$(wc -l < "$BATS_TEST_TMPDIR/wrap/killall.log")" -ge 3 ]
}
