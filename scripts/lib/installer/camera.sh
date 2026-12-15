#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Module: camera
# K2 ustreamer camera setup: replace the stock proprietary WebRTC pipeline
# (which HelixScreen and stock fluidd/mainsail cannot consume) with a static ustreamer MJPEG
# server, point both UIs at it, and make uninstall fully restore stock state.
#
# Reuses the framework's reversal machinery: the stock webrtc init scripts are
# disabled via record_disabled_service "sysv-chmod" so the existing
# reenable_disabled_services() (uninstall.sh) chmod +x's them back on uninstall.
# cam_app is hotplug-launched with no watchdog, so killing it is clean and it
# returns on reboot once webrtc is re-enabled.
#
# Reads: INSTALL_DIR, SUDO, _PY_BIN (via _has_python from common.sh),
#        record_disabled_service (competing_uis.sh)
# Writes: /etc/init.d/ustreamer, ${INSTALL_DIR}/config/.disabled_services,
#         ${INSTALL_DIR}/config/.webcams_backup.json,
#         ${INSTALL_DIR}/config/.camera_migrated (marker), moonraker webcams
#         [timelapse] snapshoturl in the Moonraker config files that hold one

# Source guard
[ -n "${_HELIX_CAMERA_SOURCED:-}" ] && return 0
_HELIX_CAMERA_SOURCED=1

# init.d / rc.d directories. Resolved per-call (not at source time) so the BATS
# suite can redirect them away from the host. Production callers leave the
# HELIX_INITD_DIR / HELIX_RCD_DIR env vars unset.
_initd_dir() { echo "${HELIX_INITD_DIR:-/etc/init.d}"; }
_rcd_dir()   { echo "${HELIX_RCD_DIR:-/etc/rc.d}"; }

# Marker recording that we migrated moonraker's webcam list (so uninstall knows
# to restore from the backup). Lives in INSTALL_DIR/config alongside the backup.
_camera_marker_file()  { _ledger_path .camera_migrated; }
_camera_backup_file()  { _ledger_path .webcams_backup.json; }

# Our webcam entry name in moonraker.
HELIX_WEBCAM_NAME="HelixScreen Camera"

# Marker recording which moonraker.conf we reversibly commented out the
# community "K2-Camera-main" mod's [webcam Default] iframe entry in (so uninstall
# can un-comment it). Lives in INSTALL_DIR/config; one conf path per line.
_k2cam_marker_file() { _ledger_path .k2cam_webcam_disabled; }

# The reversible prefix used to comment out the K2-Camera-main [webcam Default]
# block. Uninstall strips this exact prefix back off.
K2CAM_DISABLE_PREFIX="#helix-k2cam-disabled# "

# The on-box address of the nginx /webcam/ proxy's snapshot, which the relative
# webcam URL reaches from a browser.
K2_PROXY_SNAPSHOT_URL="http://127.0.0.1:4408/webcam/?action=snapshot"

# The comment line above a snapshoturl HelixScreen pinned in [timelapse], by
# this installer or by the app's timelapse setup (kTimelapsePinMarker in
# include/timelapse_local_installer.h, the same text). Uninstall removes it and
# the line after it.
TIMELAPSE_PIN_MARKER="# helixscreen: on-printer snapshot for timelapse"

# --- nginx /webcam/ proxy-block tuning --------------------------------------
# We register the camera through the K2's stock nginx /webcam/ proxy (see the
# URL-form choice in install_camera_k2 -- the relative form survives DHCP lease
# changes). On Tina Linux /var/log is a symlink onto the /tmp tmpfs, the K2
# ships no logrotate, and Creality's Moonraker fork puts the gcode upload temp
# file on that SAME tmpfs via tempfile.gettempdir(). So anything of ours that
# grows in /tmp eventually breaks uploads: the write fails with ENOSPC, the
# exception escapes tornado's body reader, no HTTP response is ever sent, and
# the uploading client just sees "connection reset by peer".
#
# Two directives are needed, and BOTH matter -- either one alone still fills the
# tmpfs:
#
#   access_log off       Without it nginx logs every camera request. Under the
#                        old mjpegstreamer-adaptive registration that was ~5
#                        requests/sec, ~147 MB/day.
#
#   proxy_buffering off  Without it nginx buffers the upstream response to a
#                        temp file under /tmp/lib/nginx/proxy. For a normal
#                        finite response that is harmless, but an MJPEG stream
#                        NEVER ENDS -- measured at ~950 KB/s, which fills a
#                        244 MB tmpfs in about two minutes. This is the one that
#                        bites once the webcam is registered as plain
#                        'mjpegstreamer' (a single persistent
#                        multipart/x-mixed-replace connection) rather than the
#                        per-frame-polling adaptive type.
#
# We scope both to the /webcam/ block -- the traffic we caused -- and leave the
# server-level access_log and everything else alone. Reversible on uninstall.

# The stock K2 access log fed by that proxy.
_nginx_access_log_path() { echo "${HELIX_NGINX_ACCESS_LOG:-/var/log/nginx/fluidd-access.log}"; }

# Marker recording that we edited the block. Name kept as-is for compatibility
# with installs made before proxy_buffering was added to the same edit.
_nginx_accesslog_marker_file() { _ledger_path .nginx_webcam_accesslog; }

# Tag embedded in every line we insert, making both the idempotency check and
# the removal exact rather than pattern-guessed. Deliberately a PREFIX of the
# older 'helix-managed-webcam-accesslog' tag, so a substring delete also cleans
# up lines written by the previous version of this installer.
NGINX_WEBCAM_TAG="helix-managed-webcam"

# --- Shared nginx edit helpers ----------------------------------------------
# Used by this module's /webcam/ tuning and by remote_screen.sh's route. Every
# edit goes through _nginx_edit_validated, so a config nginx rejects is put
# back byte for byte: we must never be the reason someone's web UI stops
# serving.

# nginx config path. Env-overridable so the BATS suite can redirect it off the
# host, same as _initd_dir/_rcd_dir. Resolved per-call, not at source time.
_nginx_conf_path() { echo "${HELIX_NGINX_CONF:-/etc/nginx/nginx.conf}"; }

# The nginx binary, or nothing. /usr/sbin is not on a non-root user's PATH on
# Debian, and skipping `nginx -t` there would reload an unvalidated config.
_nginx_bin() {
    if command -v nginx >/dev/null 2>&1; then
        echo nginx
        return 0
    fi
    local d
    for d in /usr/sbin /usr/local/sbin /sbin; do
        [ -x "${d}/nginx" ] && { echo "${d}/nginx"; return 0; }
    done
    return 1
}

# True when $3 (a directive name) already appears inside the `location $2`
# block of config $1, whether we put it there or the user did. Scoped to that
# block only.
_nginx_location_has_directive() {
    awk -v loc="$2" -v d="$3" '
        $1 == "location" && ($2 == loc || $2 == loc "{") && /\{/ { inblk = 1; next }
        inblk && /^[[:space:]]*\}/ { inblk = 0 }
        inblk && $1 == d { found = 1 }
        END { exit(found ? 0 : 1) }
    ' "$1"
}

# Validate the edited config and reload nginx. Returns non-zero if `nginx -t`
# rejects it, so the caller can roll back.
_nginx_validate_and_reload() {
    local bin initd
    bin="$(_nginx_bin)"
    if [ -n "$bin" ]; then
        if ! $SUDO "$bin" -t >/dev/null 2>&1; then
            return 1
        fi
    fi
    initd="$(_initd_dir)"
    if [ -x "${initd}/nginx" ]; then
        $SUDO "${initd}/nginx" reload >/dev/null 2>&1 || true
    elif [ -n "$bin" ]; then
        $SUDO "$bin" -s reload >/dev/null 2>&1 || true
    fi
    return 0
}

# Rewrite config $1 with the output of `$2.. $1` (a filter command that reads
# the config named last and prints the new one), then validate and reload.
# The backup and the new copy live outside the config's directory: a file left
# in sites-enabled/ would be loaded by nginx as a second server block.
# Returns 0 when the edit is live, 1 when nginx rejected it (the original is
# back, byte for byte), 2 when nothing was changed (the filter failed or its
# output equals the original).
_nginx_edit_validated() {
    local conf="$1" backup tmp
    shift
    tmp="$(mktemp "${TMPDIR:-/tmp}/helix-nginx-new.XXXXXX" 2>/dev/null)" || return 2
    if ! "$@" "$conf" > "$tmp" 2>/dev/null || cmp -s "$tmp" "$conf"; then
        rm -f "$tmp"
        return 2
    fi
    backup="$(mktemp "${TMPDIR:-/tmp}/helix-nginx-bak.XXXXXX" 2>/dev/null)" || { rm -f "$tmp"; return 2; }
    if ! $SUDO cp "$conf" "$backup" 2>/dev/null; then
        rm -f "$tmp" "$backup"
        return 2
    fi

    $SUDO cp "$tmp" "$conf"
    rm -f "$tmp"

    if ! _nginx_validate_and_reload; then
        $SUDO cp "$backup" "$conf"
        $SUDO rm -f "$backup"
        return 1
    fi
    $SUDO rm -f "$backup"
    return 0
}

# Delete every line of config $1 that carries tag $2. Our inserts are whole
# tagged lines, so this is their exact inverse. Returns 1 when there was no
# such line, leaving the file (and its mtime) alone.
# Written back with cp, which goes through a sites-enabled symlink to the file
# it names; `sed -i` would replace the link with a copy.
_nginx_strip_tagged_lines() {
    local tmp
    grep -q "$2" "$1" 2>/dev/null || return 1
    tmp="$(mktemp "${TMPDIR:-/tmp}/helix-nginx-new.XXXXXX" 2>/dev/null)" || return 0
    grep -v "$2" "$1" > "$tmp" 2>/dev/null
    $SUDO cp "$tmp" "$1" 2>/dev/null || true
    rm -f "$tmp"
    return 0
}

# --- /webcam/ tuning ----------------------------------------------------------

# Print config $3 with the directives above added to its first /webcam/ block.
# $1/$2 = 1 to add access_log off / proxy_buffering off.
_webcam_tune_filter() {
    awk -v tag="$NGINX_WEBCAM_TAG" -v nlog="$1" -v nbuf="$2" '
        {
            print
            if (!ins && $0 ~ /^[[:space:]]*location[[:space:]]+\/webcam\/[[:space:]]*\{/) {
                match($0, /^[[:space:]]*/)
                indent = substr($0, 1, RLENGTH) "    "
                if (nlog == 1)
                    print indent "access_log off; # " tag ": camera frames would fill the tmpfs log"
                if (nbuf == 1)
                    print indent "proxy_buffering off; # " tag ": endless MJPEG stream would buffer into the tmpfs"
                ins = 1
            }
        }
    ' "$3"
}

# Add the directives above to the stock /webcam/ proxy block. Idempotent, and
# per-directive: a block that already has one keeps it and gains only the other.
# Every unexpected shape is a clean skip, never an error: no nginx.conf, no
# /webcam/ block (a replaced nginx is not ours to edit), or both already set.
_tune_webcam_proxy_block() {
    local conf need_log need_buf rc
    conf="$(_nginx_conf_path)"
    [ -f "$conf" ] || return 0

    grep -q '^[[:space:]]*location[[:space:]]\+/webcam/[[:space:]]*{' "$conf" 2>/dev/null || return 0

    need_log=1; need_buf=1
    _nginx_location_has_directive "$conf" /webcam/ access_log && need_log=0
    _nginx_location_has_directive "$conf" /webcam/ proxy_buffering && need_buf=0
    [ "$need_log" -eq 0 ] && [ "$need_buf" -eq 0 ] && return 0

    rc=0
    _nginx_edit_validated "$conf" _webcam_tune_filter "$need_log" "$need_buf" || rc=$?
    case "$rc" in
        0) ;;
        1)
            log_warn "nginx rejected the config after tuning the /webcam/ block — reverted"
            return 1
            ;;
        *) return 0 ;;
    esac

    $SUDO touch "$(_nginx_accesslog_marker_file)"
    log_info "Tuned nginx /webcam/ block (no access log, no proxy buffering) so the camera cannot fill the K2's tmpfs"
    return 0
}

# Reverse _tune_webcam_proxy_block. Strips only our tagged lines, and only when
# the marker says we were the ones who added them.
_restore_webcam_proxy_block() {
    local marker conf
    marker="$(_nginx_accesslog_marker_file)"
    [ -f "$marker" ] || return 0

    conf="$(_nginx_conf_path)"
    if [ -f "$conf" ]; then
        _nginx_strip_tagged_lines "$conf" "$NGINX_WEBCAM_TAG" || true
        _nginx_validate_and_reload || \
            log_warn "nginx rejected the config after untuning the /webcam/ block"
        log_info "Restored the stock nginx /webcam/ block"
    fi
    $SUDO rm -f "$marker"
    return 0
}

# Empty an already-oversized fluidd-access.log. An affected K2 arrives here with
# its tmpfs already full, so preventing further growth is not enough to unwedge
# uploads. The file is on tmpfs and is cleared on every reboot anyway, and the
# traffic in it is ours, so truncating is safe.
_truncate_oversized_webcam_log() {
    local log max size
    log="$(_nginx_access_log_path)"
    [ -f "$log" ] || return 0

    max="${HELIX_WEBCAM_LOG_MAX_BYTES:-20971520}"
    size="$(wc -c < "$log" 2>/dev/null | tr -d ' ')"
    [ -n "$size" ] || return 0
    [ "$size" -gt "$max" ] 2>/dev/null || return 0

    log_warn "nginx access log is $((size / 1024 / 1024)) MB and filling the tmpfs — truncating"
    log_warn "  (${log} is volatile; it is cleared on every reboot)"
    if [ -n "$SUDO" ]; then
        $SUDO sh -c ': > "$1"' _ "$log" 2>/dev/null || true
    else
        : > "$log" 2>/dev/null || true
    fi
    return 0
}

# Detect the community "K2-Camera-main" mod. It REPLACES Moonraker (backs up
# /usr/share/moonraker -> /usr/share/moonraker_backup, drops in its own copy)
# and ships an iframe camera viewer whose [webcam Default] entry conflicts with
# HelixScreen's ustreamer camera. Signature = the mod's source dir OR its
# Moonraker backup exists. Paths are env-overridable so the BATS suite can point
# them at temp dirs. Returns 0 if detected, 1 otherwise.
_detect_k2_camera_mod() {
    local k2cam_dir k2cam_mr_backup
    k2cam_dir="${HELIX_K2CAM_DIR:-/root/K2-Camera-main}"
    k2cam_mr_backup="${HELIX_K2CAM_MR_BACKUP:-/usr/share/moonraker_backup}"
    [ -d "$k2cam_dir" ] || [ -d "$k2cam_mr_backup" ]
}

# Locate the moonraker.conf that actually contains the [webcam Default] iframe
# entry. Search order: find_moonraker_conf (if available), then the K2-Camera
# Moonraker location, then the standard MOONRAKER_CONF_PATHS. The base for the
# K2-Camera location and the standard paths is env-overridable for tests via
# HELIX_K2CAM_MR_DIR. Echoes the first existing file whose contents contain a
# "[webcam Default]" line, or empty.
_locate_k2cam_webcam_conf() {
    local mr_dir candidate conf
    mr_dir="${HELIX_K2CAM_MR_DIR:-/usr/share/moonraker}"

    # find_moonraker_conf is defined in moonraker.sh; it may not be sourced in
    # every context, so guard the call.
    if command -v find_moonraker_conf >/dev/null 2>&1; then
        candidate="$(find_moonraker_conf 2>/dev/null)"
        if [ -n "$candidate" ] && [ -f "$candidate" ] && \
            grep -q '^\[webcam Default\]' "$candidate" 2>/dev/null; then
            echo "$candidate"
            return 0
        fi
    fi

    # The K2-Camera-main Moonraker copy keeps its conf here.
    candidate="${mr_dir}/moonraker.conf"
    if [ -f "$candidate" ] && grep -q '^\[webcam Default\]' "$candidate" 2>/dev/null; then
        echo "$candidate"
        return 0
    fi

    # Standard search paths (defined in moonraker.sh).
    for conf in ${MOONRAKER_CONF_PATHS:-}; do
        if [ -f "$conf" ] && grep -q '^\[webcam Default\]' "$conf" 2>/dev/null; then
            echo "$conf"
            return 0
        fi
    done

    echo ""
}

# Reversibly comment out the K2-Camera-main [webcam Default] iframe section in
# whichever moonraker.conf contains it, record the affected path for reversal,
# and restart Moonraker. Comments the block from the "[webcam Default]" header
# through the line before the next "[section]" header / a blank line / EOF, by
# prefixing each line with K2CAM_DISABLE_PREFIX. Idempotent: lines already
# prefixed are skipped, and the marker is not duplicated.
_disable_k2cam_webcam() {
    local conf marker tmp
    conf="$(_locate_k2cam_webcam_conf)"
    if [ -z "$conf" ]; then
        log_warn "K2-Camera-main detected, but no moonraker.conf with a [webcam Default] entry was found — nothing to disable."
        return 0
    fi

    # Comment the [webcam Default] block via awk (robust for the section range).
    tmp="$(mktemp)"
    awk -v pfx="$K2CAM_DISABLE_PREFIX" '
        BEGIN { in_block = 0 }
        # Already-disabled lines: pass through untouched (idempotent).
        index($0, pfx) == 1 { print; next }
        # Header of the block: enter, comment it.
        /^\[webcam Default\]/ { in_block = 1; print pfx $0; next }
        in_block {
            # End of the block: next section header, a blank line, then stop.
            if ($0 ~ /^\[/ || $0 ~ /^[[:space:]]*$/) { in_block = 0; print; next }
            print pfx $0; next
        }
        { print }
    ' "$conf" > "$tmp"

    if [ -s "$tmp" ]; then
        $(file_sudo "$conf") cp "$tmp" "$conf" 2>/dev/null || \
            log_warn "Could not write commented [webcam Default] back to $conf"
    fi
    rm -f "$tmp"

    # Record the affected conf path for reversal (idempotent — no duplicates).
    marker="$(_k2cam_marker_file)"
    if [ -n "${INSTALL_DIR:-}" ] && [ ! -d "${INSTALL_DIR}/config" ]; then
        $(file_sudo "${INSTALL_DIR}") mkdir -p "${INSTALL_DIR}/config"
    fi
    if [ ! -f "$marker" ] || ! grep -qF "$conf" "$marker" 2>/dev/null; then
        echo "$conf" | $(file_sudo "${INSTALL_DIR}/config") tee -a "$marker" >/dev/null
    fi

    log_info "Commented the K2-Camera-main [webcam Default] entry in $conf (reversible)."
    restart_moonraker
}

# Detect the K2's primary LAN IPv4 address (busybox-compatible).
# Strategy:
#   1. `ip route get 1.1.1.1` and pull the "src <addr>" field (the address the
#      kernel would use to reach the internet — i.e. the primary LAN IP).
#   2. Fall back to the default-route interface's first inet address.
#   3. Fall back to the first non-loopback inet address from `ip addr`.
# Echoes the address, or empty if none found.
detect_lan_ip() {
    local ip_addr=""

    if command -v ip >/dev/null 2>&1; then
        # 1. src field from a route lookup toward a public address.
        ip_addr=$(ip route get 1.1.1.1 2>/dev/null | \
            awk '{ for (i = 1; i <= NF; i++) if ($i == "src") { print $(i+1); exit } }')

        # 2. Default-route interface's first inet address.
        if [ -z "$ip_addr" ]; then
            local def_iface
            def_iface=$(ip route 2>/dev/null | awk '/^default/ { print $5; exit }')
            if [ -n "$def_iface" ]; then
                ip_addr=$(ip -4 addr show "$def_iface" 2>/dev/null | \
                    awk '/inet / { sub(/\/.*/, "", $2); print $2; exit }')
            fi
        fi

        # 3. First non-loopback inet address anywhere.
        if [ -z "$ip_addr" ]; then
            ip_addr=$(ip -4 addr show 2>/dev/null | \
                awk '/inet / && $2 !~ /^127\./ { sub(/\/.*/, "", $2); print $2; exit }')
        fi
    fi

    # Last resort: ifconfig (busybox) for boxes without iproute2.
    if [ -z "$ip_addr" ] && command -v ifconfig >/dev/null 2>&1; then
        ip_addr=$(ifconfig 2>/dev/null | \
            awk '/inet (addr:)?[0-9]/ {
                for (i = 1; i <= NF; i++) {
                    a = $i; sub(/^addr:/, "", a)
                    if (a ~ /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/ && a !~ /^127\./) { print a; exit }
                }
            }')
    fi

    echo "$ip_addr"
}

# Query moonraker's webcam list, return the raw JSON "webcams" array (the value
# of result.webcams) on stdout, or empty on any failure. Uses python3/urllib
# (K2 has no curl/wget). Caller is responsible for parsing.
_moonraker_get_webcams_json() {
    _has_python || return 1
    "$_PY_BIN" - "$(installer_moonraker_url)" <<'PYEOF' 2>/dev/null
import json, sys, urllib.request
base = sys.argv[1].rstrip('/')
try:
    with urllib.request.urlopen(base + '/server/webcams/list', timeout=5) as r:
        data = json.load(r)
    cams = data.get('result', {}).get('webcams', [])
    sys.stdout.write(json.dumps(cams))
except Exception:
    sys.exit(1)
PYEOF
}

# Returns 0 if moonraker already has a webcam exposing a usable MJPEG/ustreamer
# stream (service name contains mjpeg/ustreamer AND a non-empty stream_url).
# Used to bail out without stomping a working camera setup.
_moonraker_has_usable_mjpeg() {
    _has_python || return 1
    "$_PY_BIN" - "$(installer_moonraker_url)" <<'PYEOF' 2>/dev/null
import json, sys, urllib.request
base = sys.argv[1].rstrip('/')
try:
    with urllib.request.urlopen(base + '/server/webcams/list', timeout=5) as r:
        data = json.load(r)
except Exception:
    sys.exit(2)  # unreachable -> not "has usable" (distinct from found)
cams = data.get('result', {}).get('webcams', [])
for c in cams:
    svc = (c.get('service') or '').lower()
    url = c.get('stream_url') or ''
    if ('mjpeg' in svc or 'ustreamer' in svc) and url.strip():
        sys.exit(0)   # found a usable one
sys.exit(1)           # none found
PYEOF
}

# Returns 0 if moonraker's webcam list contains an entry we installed (its name
# == $HELIX_WEBCAM_NAME, "HelixScreen Camera"). Lets install_camera_k2 tell our
# own camera apart from a third-party one: a usable-but-ours camera must NOT
# short-circuit the function on upgrade (we want to converge it — re-register
# with the corrected service type, refresh the init script), whereas a usable
# third-party camera should be left untouched.
_moonraker_has_our_webcam() {
    _has_python || return 1
    "$_PY_BIN" - "$(installer_moonraker_url)" "$HELIX_WEBCAM_NAME" <<'PYEOF' 2>/dev/null
import json, sys, urllib.request
base, name = sys.argv[1].rstrip('/'), sys.argv[2]
try:
    with urllib.request.urlopen(base + '/server/webcams/list', timeout=5) as r:
        data = json.load(r)
except Exception:
    sys.exit(2)  # unreachable -> not "ours" (distinct from found)
cams = data.get('result', {}).get('webcams', [])
for c in cams:
    if c.get('name', '') == name:
        sys.exit(0)   # our webcam is registered
sys.exit(1)           # not ours
PYEOF
}

# Returns 0 if moonraker lists a camera played straight from Creality's own
# WebRTC server (service "webrtc-crealityk2rtc", which the k2-improvements
# Fluidd patch adds). That setup needs cam_app running, so taking the camera
# device for ustreamer would leave its entry pointing at a dead server.
_moonraker_has_creality_webrtc_cam() {
    local cams
    cams="$(_moonraker_get_webcams_json)" || return 1
    printf '%s' "$cams" | "$_PY_BIN" -c '
import json, sys
cams = json.load(sys.stdin)
sys.exit(0 if any((c.get("service") or "").lower() == "webrtc-crealityk2rtc" for c in cams) else 1)
' 2>/dev/null
}

# Probe whether ustreamer is listening on the given port (busybox-compatible).
# Tries python3 socket connect first; falls back to the /snapshot endpoint.
# Args: $1 = port. Returns 0 if reachable.
_ustreamer_listening() {
    local port="$1"
    if _has_python; then
        "$_PY_BIN" - "$port" <<'PYEOF' 2>/dev/null && return 0
import socket, sys
port = int(sys.argv[1])
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.settimeout(3)
try:
    s.connect(('127.0.0.1', port))
    sys.exit(0)
except Exception:
    sys.exit(1)
finally:
    s.close()
PYEOF
    fi
    return 1
}

# Back up moonraker's current webcam list to the backup file (for restore on
# uninstall) and drop the migration marker. Idempotent: never overwrites an
# existing backup (the first backup is the true pre-HelixScreen state; a second
# install pass must not archive our own migrated list as if it were stock).
# Args: $1 = webcams JSON array
_record_webcam_backup() {
    local cams_json="$1"
    local backup marker
    backup="$(_camera_backup_file)"
    marker="$(_camera_marker_file)"

    if [ -n "${INSTALL_DIR:-}" ] && [ ! -d "${INSTALL_DIR}/config" ]; then
        $(file_sudo "${INSTALL_DIR}") mkdir -p "${INSTALL_DIR}/config"
    fi

    if [ ! -f "$backup" ]; then
        printf '%s' "$cams_json" | $(file_sudo "${INSTALL_DIR}/config") tee "$backup" >/dev/null
    fi
    # Marker is harmless to (re)touch; presence is what uninstall checks.
    $(file_sudo "${INSTALL_DIR}/config") touch "$marker" 2>/dev/null || \
        : > "$marker" 2>/dev/null || true
}

# Probe the K2's stock nginx webcam proxy (location /webcam/ -> 127.0.0.1:8080,
# fronted on port 4408). When it serves an image, a RELATIVE stream URL
# (/webcam/?action=stream) is preferable to an absolute http://<lan_ip>:8080 one:
# the relative form resolves against whatever origin the client loaded fluidd from,
# so it survives DHCP lease changes and multi-homed eth/wlan interface flips that
# would otherwise strand a baked-in absolute IP (the "camera dead in fluidd after a
# while" failure). Returns 0 only when the proxy returns an image snapshot.
_k2_webcam_proxy_serves() {
    _has_python || return 1
    "$_PY_BIN" - "$K2_PROXY_SNAPSHOT_URL" <<'PYEOF' 2>/dev/null
import sys, urllib.request
try:
    with urllib.request.urlopen(
            sys.argv[1], timeout=4) as r:
        ct = (r.headers.get('Content-Type') or '').lower()
        sys.exit(0 if r.status == 200 and ct.startswith('image/') else 1)
except Exception:
    sys.exit(1)
PYEOF
}

# Delete the stock iframe "Default" webcam (if present) and POST our ustreamer
# webcam pointed at the given stream/snapshot URLs. Idempotent on the moonraker
# side: POST /server/webcams/item upserts by name, so re-running just refreshes it.
# Args: $1 = stream_url, $2 = snapshot_url. Returns non-zero only on hard python
# failure.
_moonraker_migrate_webcams() {
    local stream_url="$1" snap_url="$2"
    _has_python || return 1
    "$_PY_BIN" - "$(installer_moonraker_url)" "$stream_url" "$snap_url" "$HELIX_WEBCAM_NAME" <<'PYEOF' 2>/dev/null
import json, sys, urllib.request, urllib.parse
base, stream, snap, name = sys.argv[1].rstrip('/'), sys.argv[2], sys.argv[3], sys.argv[4]

def req(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(base + path, data=data, method=method)
    if data is not None:
        r.add_header('Content-Type', 'application/json')
    with urllib.request.urlopen(r, timeout=5) as resp:
        return json.load(resp)

# Drop the stock iframe/webrtc "Default" webcam if it exists (it points at the
# proprietary WebRTC iframe HelixScreen/fluidd can't render). Only DATABASE-
# sourced entries can be removed via the API; a `source: config` webcam (e.g.
# the DnG K2-Camera hack defines one in moonraker.conf) is read-only here — we
# leave it and print CONFIG_DEFAULT_LEFT so the shell can warn the user.
try:
    cams = req('GET', '/server/webcams/list').get('result', {}).get('webcams', [])
    for c in cams:
        nm = c.get('name', '')
        svc = (c.get('service') or '').lower()
        src = (c.get('source') or '').lower()
        if nm == 'Default' and ('iframe' in svc or 'webrtc' in svc):
            if src == 'config':
                sys.stdout.write('CONFIG_DEFAULT_LEFT\n')
            else:
                req('DELETE', '/server/webcams/item?name=' + urllib.parse.quote(nm))
except Exception:
    pass  # non-fatal; the POST below is what matters

try:
    # Service type, and why it is neither of the two obvious alternatives:
    #
    #   NOT 'ustreamer': fluidd/mainsail render MJPEG by service type and ship no
    #   'ustreamer' renderer -- it shows "service not supported!" and never
    #   displays frames.
    #
    #   NOT 'mjpegstreamer-adaptive': that mode fetches ONE HTTP REQUEST PER
    #   FRAME (each with a &cacheBust= param to defeat caching), up to target_fps.
    #   On the K2 that meant ~5 request/response cycles a second through nginx
    #   and ustreamer on a 488 MB SoC, and its access-log volume filled the /tmp
    #   tmpfs -- which is also where Creality's Moonraker fork puts the upload
    #   temp file, so gcode uploads then died mid-stream with ENOSPC and the
    #   client saw "connection reset by peer".
    #
    # Plain 'mjpegstreamer' consumes ustreamer's /stream as a single persistent
    # multipart/x-mixed-replace connection: one request instead of thousands per
    # minute. It renders in fluidd (both renderers ship in 1.30.0) and mainsail,
    # and still matches HelixScreen's own is_mjpeg consumer check (which keys on
    # the 'mjpeg' substring). Frame rate stays governed server-side by
    # ustreamer's own --desired-fps in helixscreen-ustreamer-k2.sh.
    req('POST', '/server/webcams/item', {
        'name': name,
        'service': 'mjpegstreamer',
        'stream_url': stream,
        'snapshot_url': snap,
        'enabled': True,
        'target_fps': 15,
    })
except Exception:
    sys.exit(1)
sys.exit(0)
PYEOF
}

# Print each file Moonraker loads that matches extended regex @1, one per line.
# Starts from the conf the running Moonraker loads, which on a K2 lives outside
# printer_data, else the one find_moonraker_conf answers.
_moonraker_loaded_files_matching() {
    local conf
    conf="$(running_moonraker_conf)"
    [ -n "$conf" ] || conf="$(find_moonraker_conf)"
    [ -n "$conf" ] || return 0
    helix_conf_files_matching "$conf" "$(running_moonraker_root)" "$1"
}

# True when a [timelapse] section in file @1 sets snapshoturl or camera: the
# user's own choice of what the plugin records. Moonraker reads option names in
# any case, and a second spelling of one is an error that stops it starting.
_timelapse_section_chooses_camera() {
    awk 'BEGIN { r = 1 }
         /^\[/ { s = ($0 ~ /^\[timelapse\][ \t\r]*$/) }
         s && tolower($0) ~ /^[ \t]*(snapshoturl|camera)[ \t]*[:=]/ { r = 0 }
         END { exit r }' "$1"
}

# moonraker-timelapse fetches frames on the printer and turns a relative
# snapshot_url into http://localhost<path>, port 80, where a K2 serves no
# camera. Pin [timelapse] snapshoturl to @1, then restart Moonraker.
# Moonraker merges [timelapse] across the files it loads, the later file
# winning per option, so every file is checked first: a snapshoturl or camera
# in any of them is the user's and nothing is pinned. Otherwise the pin goes
# into the first file holding [timelapse] that is not a firmware mod's. A URL
# holding whitespace, '#' or ';' is refused, as a config value cannot carry it
# whole. No
# [timelapse] section means the plugin is not installed: nothing is added, and
# its setup wizard pins the URL itself.
_pin_timelapse_snapshot_url() {
    local url="$1" file tmp files target=""
    # A config value ends at whitespace before a comment character.
    case "$url" in
        "" | *[[:space:]\#\;]*)
            log_warn "Not pinning timelapse to a snapshot URL Moonraker's config cannot hold: $url"
            return 0 ;;
    esac
    files="$(_moonraker_loaded_files_matching '^\[timelapse\][[:space:]]*$')"
    while IFS= read -r file; do
        [ -n "$file" ] || continue
        _timelapse_section_chooses_camera "$file" && return 0
        if [ -z "$target" ] && ! host_path_is_mod_owned "$file"; then
            target="$file"
        fi
    done <<PIN_FILES
$files
PIN_FILES
    if [ -z "$target" ]; then
        [ -n "$files" ] && log_warn "[timelapse] is only in files the firmware mod owns - leaving its snapshot URL alone"
        return 0
    fi
    tmp="$(mktemp)"
    awk -v mark="$TIMELAPSE_PIN_MARKER" -v url="$url" '
        { print }
        !done && /^\[timelapse\][ \t\r]*$/ { print mark; print "snapshoturl: " url; done = 1 }
    ' "$target" > "$tmp"
    if [ -s "$tmp" ] && $(file_sudo "$target") cp "$tmp" "$target" 2>/dev/null; then
        log_info "Pointed timelapse at the camera on the printer ($url) in $target"
        rm -f "$tmp"
        restart_moonraker
    else
        log_warn "Could not set the timelapse snapshot URL in $target"
        rm -f "$tmp"
    fi
    return 0
}

# Remove every snapshoturl _pin_timelapse_snapshot_url added, with its marker,
# and restart Moonraker when one was there.
_unpin_timelapse_snapshot_url() {
    local file tmp files changed=false
    files="$(_moonraker_loaded_files_matching "^${TIMELAPSE_PIN_MARKER}\$")"
    while IFS= read -r file; do
        [ -n "$file" ] || continue
        tmp="$(mktemp)"
        awk -v mark="$TIMELAPSE_PIN_MARKER" '
            skip { skip = 0; if ($0 ~ /^snapshoturl[ \t]*[:=]/) next }
            $0 == mark { skip = 1; next }
            { print }
        ' "$file" > "$tmp"
        if [ -s "$tmp" ] && $(file_sudo "$file") cp "$tmp" "$file" 2>/dev/null; then
            changed=true
        else
            log_warn "Could not remove the timelapse snapshot URL from $file"
        fi
        rm -f "$tmp"
    done <<UNPIN_FILES
$files
UNPIN_FILES
    [ "$changed" = true ] && restart_moonraker
    return 0
}

# Install the ustreamer camera setup on K2. No-op on any other platform.
# Idempotent and reversal-aware. See module header.
# Args: $1 = platform
install_camera_k2() {
    local platform="${1:-}"
    [ "$platform" = "k2" ] || return 0
    if image_ships_helixscreen_units "$platform"; then
        log_info "This firmware runs its own cameras: leaving them as they are"
        return 0
    fi

    log_info "Configuring K2 ustreamer camera..."

    # (a0) DETECT the community "K2-Camera-main" mod and reversibly disable its
    # conflicting [webcam Default] iframe entry. Runs BEFORE the usable-MJPEG
    # early-return so it fires even when our camera is already set up. We do NOT
    # undo their Moonraker swap — that's their restore.sh's job.
    if _detect_k2_camera_mod; then
        log_warn "Detected the community 'K2-Camera-main' mod (it replaces Moonraker and"
        log_warn "ships an iframe camera viewer that conflicts with HelixScreen's camera)."
        log_warn "Disabling its conflicting [webcam Default] iframe entry (reversible)."
        log_warn "To fully remove the mod and restore stock Moonraker, run:"
        log_warn "    /root/K2-Camera-main/restore.sh"
        _disable_k2cam_webcam
    fi

    # (a) DETECT: don't stomp an already-working MJPEG/ustreamer camera.
    # Leave a third-party working camera alone, but always converge OUR OWN setup
    # on upgrade (re-register with the corrected service type, refresh the init
    # script). _moonraker_has_our_webcam() keys on the "HelixScreen Camera" name.
    if _moonraker_has_usable_mjpeg && ! _moonraker_has_our_webcam; then
        log_info "Moonraker already exposes a usable MJPEG camera we did not install — leaving it untouched"
        return 0
    fi
    if _moonraker_has_creality_webrtc_cam && ! _moonraker_has_our_webcam; then
        log_info "Found a camera using Creality's own WebRTC stream (service webrtc-crealityk2rtc,"
        log_info "e.g. from k2-improvements' Fluidd patch) — leaving the stock camera running."
        log_info "HelixScreen can only show MJPEG, so its camera view will stay empty. To use"
        log_info "HelixScreen's camera instead, delete that camera in Fluidd and re-run the installer."
        return 0
    fi

    # (b) Verify the bundled ustreamer binary is present + executable.
    local ustreamer_bin="${INSTALL_DIR}/bin/ustreamer"
    if [ ! -x "$ustreamer_bin" ]; then
        log_warn "ustreamer binary missing or not executable at $ustreamer_bin"
        log_warn "Skipping K2 camera setup (release bundle may be incomplete)"
        return 0
    fi

    # (c) Free the device: disable + stop the stock WebRTC pipeline so ustreamer
    # can claim exclusive /dev/video0. chmod a-x mirrors the competing_uis
    # pattern and is recorded as sysv-chmod so uninstall's
    # reenable_disabled_services() chmod +x's them back. cam_app is
    # hotplug-launched (no watchdog) so killing it is clean.
    log_info "Switching the K2 camera from Creality's WebRTC stream to MJPEG (ustreamer):"
    log_info "  HelixScreen and stock Fluidd/Mainsail cannot play Creality's WebRTC stream,"
    log_info "  and only one program can hold the camera at a time."
    log_warn "  While HelixScreen is installed, the camera in Creality Print, Creality Cloud"
    log_warn "  and Creality's AI camera features will not work. Running the HelixScreen"
    log_warn "  uninstaller restores the stock camera."

    local initd script
    initd="$(_initd_dir)"
    for script in "${initd}/webrtc" "${initd}/webrtc_local"; do
        if [ -f "$script" ]; then
            log_info "Disabling stock WebRTC init script: $script"
            $SUDO "$script" stop 2>/dev/null || true
            $SUDO chmod a-x "$script" 2>/dev/null || true
            record_disabled_service "sysv-chmod" "$script"
        fi
    done
    # Release the device held by the stock capture apps (ignore errors).
    killall cam_app cam_sub_app 2>/dev/null || true

    # (d) Install + enable the procd ustreamer service (idempotent).
    local svc_dest="${initd}/ustreamer"
    local svc_src="${INSTALL_DIR}/config/helixscreen-ustreamer-k2.sh"
    if [ ! -f "$svc_src" ]; then
        log_warn "ustreamer init source missing: $svc_src — skipping camera service install"
        return 0
    fi

    # procd runs this file verbatim, so the binary it names has to be rewritten
    # to this install's root. Staging the rewrite rather than editing in place
    # keeps the compare below meaningful: it has to test what will be installed.
    local svc_staged="${TMP_DIR:-/tmp}/helixscreen-ustreamer-k2.sh.staged"
    if ! sed "s|^USTREAMER_BIN=.*|USTREAMER_BIN=\"${INSTALL_DIR}/bin/ustreamer\"|" \
            "$svc_src" > "$svc_staged" 2>/dev/null; then
        log_warn "Could not stage ustreamer init script — skipping camera service install"
        return 0
    fi

    # Overwrite-if-differs (not skip-if-exists) is how upgrades ship init-script
    # logic fixes — e.g. the newer script reclaims /dev/video0 by killing the
    # stock cam_app grabber before launching ustreamer (the "NO LIVE VIDEO" fix).
    # The script's editable config block is just our standard defaults, so
    # clobbering it on upgrade is acceptable.
    if [ -f "$svc_dest" ] && cmp -s "$svc_staged" "$svc_dest"; then
        log_info "ustreamer init script already current at $svc_dest"
    else
        if [ -f "$svc_dest" ]; then
            log_info "Updating ustreamer init script (migrating to current version)..."
        else
            log_info "Installing ustreamer procd init script..."
        fi
        $SUDO cp "$svc_staged" "$svc_dest" 2>/dev/null || \
            log_warn "Could not install ustreamer init at $svc_dest"
        $SUDO chmod +x "$svc_dest" 2>/dev/null || true
        $SUDO "$svc_dest" enable 2>/dev/null || \
            log_warn "ustreamer enable failed — camera may not autostart at boot"
    fi

    # Always (re)start; restart is safe if already running.
    if [ -x "$svc_dest" ]; then
        $SUDO "$svc_dest" restart 2>/dev/null || $SUDO "$svc_dest" start 2>/dev/null || true
    fi

    # Verify it's actually listening before we point moonraker at it. The retry
    # count is overridable (HELIX_USTREAMER_PROBE_TRIES) so tests can skip the
    # multi-second wait when no real ustreamer is running.
    local port="8080"
    local tries="${HELIX_USTREAMER_PROBE_TRIES:-5}"
    local i=0 listening=false
    while [ "$i" -lt "$tries" ]; do
        if _ustreamer_listening "$port"; then
            listening=true
            break
        fi
        i=$((i + 1))
        [ "$i" -lt "$tries" ] && sleep 1
    done
    if [ "$listening" = true ]; then
        log_success "ustreamer is serving MJPEG on :$port"
    else
        log_warn "ustreamer does not appear to be listening on :$port (check /dev/video0)"
    fi

    # (d2) Keep our own camera traffic from filling the K2's tmpfs. Must run
    # before the Moonraker section, which returns early when Moonraker is down.
    _tune_webcam_proxy_block || true
    _truncate_oversized_webcam_log

    # (e) Moonraker webcam migration (preserve/fix fluidd). Back up the current
    # list, then delete the stock iframe and add our ustreamer webcam. If
    # moonraker is unreachable, warn but leave ustreamer running (the camera
    # works once moonraker comes up — don't fail the whole install).
    # Guard the assignment: _moonraker_get_webcams_json exits non-zero when
    # Moonraker is unreachable, which would abort under the installer's `set -e`.
    local cams_json=""
    cams_json="$(_moonraker_get_webcams_json)" || cams_json=""
    if [ -z "$cams_json" ]; then
        log_warn "Moonraker unreachable at $(installer_moonraker_url) - ustreamer is running, but"
        log_warn "the webcam was not registered. It will work once Moonraker is up;"
        log_warn "re-run the installer or add the webcam manually if needed."
        return 0
    fi

    # Choose the webcam URL form. Prefer a RELATIVE URL served through the K2's
    # stock nginx /webcam/ proxy — it is immune to the DHCP lease changes and
    # eth/wlan interface flips that strand an absolute http://<lan_ip>:8080 URL
    # (fluidd resolves it against its own origin). Only fall back to the absolute
    # LAN IP when that proxy isn't serving (non-stock nginx), which still needs a
    # detected IP. Note: a remote HelixScreen consumer must reach the K2 through
    # the same nginx front (port 4408) for the relative form to resolve.
    local stream_url snap_url reg_desc
    if _k2_webcam_proxy_serves; then
        stream_url="/webcam/?action=stream"
        snap_url="/webcam/?action=snapshot"
        reg_desc="$stream_url (via nginx proxy)"
    else
        # A pin an earlier run made names the proxy, which no longer serves.
        _unpin_timelapse_snapshot_url
        local lan_ip
        lan_ip="$(detect_lan_ip)"
        if [ -z "$lan_ip" ]; then
            log_warn "Could not determine the K2's LAN IP and the nginx /webcam/ proxy is not serving — skipping webcam registration"
            log_warn "ustreamer is running on :$port; add the webcam manually if needed."
            return 0
        fi
        stream_url="http://${lan_ip}:${port}/stream"
        snap_url="http://${lan_ip}:${port}/snapshot"
        reg_desc="http://${lan_ip}:${port}/"
    fi

    # Record the pre-migration list ONCE (true stock state) for reversal.
    _record_webcam_backup "$cams_json"

    log_info "Registering ustreamer webcam (${reg_desc}) in Moonraker..."
    local migrate_out
    if migrate_out="$(_moonraker_migrate_webcams "$stream_url" "$snap_url")"; then
        log_note "Moonraker webcam configured for HelixScreen + fluidd"
        if [ "$snap_url" = "/webcam/?action=snapshot" ]; then
            _pin_timelapse_snapshot_url "$K2_PROXY_SNAPSHOT_URL"
        fi
        case "$migrate_out" in
            *CONFIG_DEFAULT_LEFT*)
                log_warn "A stock 'Default' webcam is defined in your Moonraker *config* (e.g. the K2-Camera hack) — it can't be removed via the API."
                log_warn "  HelixScreen uses the MJPEG stream regardless; fluidd will list both until you remove that config entry."
                ;;
        esac
    else
        log_warn "Failed to register the ustreamer webcam in Moonraker"
        log_warn "ustreamer is running on :$port; add it manually in fluidd if needed."
    fi
}

# Reverse install_camera_k2. No-op on any other platform. Idempotent.
# NOTE: re-enabling the stock webrtc init scripts is handled by the framework's
# reenable_disabled_services() (chmod +x on the recorded sysv-chmod entries);
# we deliberately do NOT duplicate that here. cam_app returns on reboot.
# Args: $1 = platform
uninstall_camera_k2() {
    local platform="${1:-}"
    [ "$platform" = "k2" ] || return 0

    log_info "Removing K2 ustreamer camera..."

    # (a) Stop, disable, and remove the ustreamer service + binary.
    local initd rcd svc_dest
    initd="$(_initd_dir)"
    rcd="$(_rcd_dir)"
    svc_dest="${initd}/ustreamer"
    if [ -f "$svc_dest" ]; then
        $SUDO "$svc_dest" stop 2>/dev/null || true
        $SUDO "$svc_dest" disable 2>/dev/null || true
        $SUDO rm -f "$svc_dest"
        # Belt-and-suspenders: drop any procd rc.d symlinks it created.
        $SUDO rm -f "${rcd}/S95ustreamer" "${rcd}/K05ustreamer" 2>/dev/null || true
    fi
    killall ustreamer 2>/dev/null || true
    $SUDO rm -f "${INSTALL_DIR}/bin/ustreamer" 2>/dev/null || true

    # (a2) Put the nginx /webcam/ block back the way we found it.
    _restore_webcam_proxy_block

    # (a3) The pinned timelapse URL names the proxy, which stops serving a camera.
    _unpin_timelapse_snapshot_url

    # (b) Restore moonraker webcams from the backup, if we migrated them.
    local marker backup
    marker="$(_camera_marker_file)"
    backup="$(_camera_backup_file)"
    if [ -f "$marker" ]; then
        if [ -f "$backup" ] && _has_python; then
            log_info "Restoring Moonraker webcam list from backup..."
            "$_PY_BIN" - "$(installer_moonraker_url)" "$backup" "$HELIX_WEBCAM_NAME" <<'PYEOF' 2>/dev/null || \
                log_warn "Could not fully restore Moonraker webcams (Moonraker may be down)"
import json, sys, urllib.request, urllib.parse
base, backup_path, name = sys.argv[1].rstrip('/'), sys.argv[2], sys.argv[3]

def req(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(base + path, data=data, method=method)
    if data is not None:
        r.add_header('Content-Type', 'application/json')
    with urllib.request.urlopen(r, timeout=5) as resp:
        return json.load(resp)

# Remove our entry first.
try:
    req('DELETE', '/server/webcams/item?name=' + urllib.parse.quote(name))
except Exception:
    pass

# Re-POST every backed-up (stock) webcam entry.
try:
    with open(backup_path) as f:
        cams = json.load(f)
except Exception:
    cams = []

for c in cams:
    if not c.get('name'):
        continue
    body = {
        'name': c.get('name'),
        'service': c.get('service', 'mjpegstreamer'),
        'enabled': c.get('enabled', True),
    }
    for k in ('stream_url', 'snapshot_url', 'target_fps', 'flip_horizontal',
              'flip_vertical', 'rotation', 'aspect_ratio', 'icon', 'location'):
        if c.get(k) is not None:
            body[k] = c[k]
    try:
        req('POST', '/server/webcams/item', body)
    except Exception:
        pass
sys.exit(0)
PYEOF
        else
            log_warn "Webcam backup missing or python unavailable — only removed our entry"
        fi
        remove_state_file "$backup"
        remove_state_file "$marker"
    fi

    # (c) Re-enable the K2-Camera-main [webcam Default] entry we commented out, if
    # any. For each recorded conf path, strip the K2CAM_DISABLE_PREFIX back off,
    # then restart Moonraker so it takes effect. Finally remove the marker.
    local k2cam_marker conf tmp restored=false
    k2cam_marker="$(_k2cam_marker_file)"
    if [ -f "$k2cam_marker" ]; then
        while IFS= read -r conf; do
            [ -n "$conf" ] || continue
            [ -f "$conf" ] || continue
            log_info "Re-enabling the K2-Camera-main [webcam Default] entry in $conf..."
            tmp="$(mktemp)"
            sed "s/^${K2CAM_DISABLE_PREFIX}//" "$conf" > "$tmp"
            if [ -s "$tmp" ]; then
                $(file_sudo "$conf") cp "$tmp" "$conf" 2>/dev/null || \
                    log_warn "Could not un-comment [webcam Default] in $conf"
                restored=true
            fi
            rm -f "$tmp"
        done < "$k2cam_marker"
        [ "$restored" = true ] && restart_moonraker
        remove_state_file "$k2cam_marker"
    fi

    log_success "K2 ustreamer camera removed (stock WebRTC re-enabled on reboot)"
}
