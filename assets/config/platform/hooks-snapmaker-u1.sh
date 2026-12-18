#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Platform hooks: Snapmaker U1 (Paxx Extended Firmware)
#
# The Snapmaker U1 runs Buildroot 2024.02 (Rockchip RK3562) with busybox SysV
# init — NOT Debian/systemd. Its stock touchscreen UI is /usr/bin/gui.
# HelixScreen uses the DRM backend for double-buffered page flipping.
#
# Busybox SysV init does not respawn S99 children, and helix-screen answers the
# single SIGTERM some boots send it with exit 0, which reads as a deliberate quit.
# The release zip ships helix-watchdog for crash recovery; on top of it we opt
# into the launcher's boot-time respawn self-heal below, and decouple WiFi
# bring-up from helix-screen's lifetime so a momentary UI death never strands
# the device off-network.
#
# DRM CRTC keepalive: The U1's display is driven by a Rockchip DRM/KMS
# pipeline (rockchipdrmfb). When the stock UI process exits, the kernel's
# VOP2 driver disables the CRTC, leaving the display permanently black.
# To prevent this, we spawn a background process that holds /dev/dri/card0
# open while we kill the stock UI. Once HelixScreen opens the DRM device
# itself, the keepalive process exits — but the CRTC stays active because
# HelixScreen now has its own fd on the device.
#
# Stock UI: /usr/bin/gui (launched and relaunched by lmd)
# Camera supervisor: /usr/bin/lmd (started by /etc/init.d/S90lmd at boot, and
#   only at boot; nothing restarts it). lmd forks
#   /usr/bin/unisrv which subscribes to MQTT topic camera/request and answers
#   Klipper's TIMELAPSE_START / camera.take_a_photo RPCs.
# Touch: TLSC6x capacitive controller (tlsc6x_touch on /dev/input/event0)
# Display: 480x320 32bpp rockchipdrmfb (/dev/fb0)
# SSH access: root@<ip> (password: snapmaker) via extended firmware

# WiFi restore configuration. The stock Snapmaker app saves the user's network
# to HELIX_SAVED_WPA and loads it into wpa_supplicant at runtime; since we
# replaced the stock app, we do it ourselves (see ensure_wifi_associated).
# Overridable for tests via the environment.
HELIX_SAVED_WPA="${HELIX_SAVED_WPA:-/oem/printer_data/gui/wpa_supplicant.conf}"
HELIX_WIFI_FLAG="${HELIX_WIFI_FLAG:-/tmp/helix-wifi-restore.active}"
HELIX_WIFI_IFACE="${HELIX_WIFI_IFACE:-wlan0}"

# Stop Snapmaker's stock touchscreen UI so HelixScreen can access the display.
#
# CRITICAL: We must hold /dev/dri/card0 open before killing the stock UI.
# Without this, the VOP2 driver disables the CRTC and the display goes
# permanently black until reboot.
platform_stop_competing_uis() {
    # Spawn a background process that holds the DRM device open.
    # It stays alive until helix-screen opens /dev/dri/card0 itself (detected
    # via /proc/*/fd), or for a maximum of 30 seconds as a safety timeout.
    # Nothing reaps it afterwards: it is bounded by that timeout, and the
    # stop path runs in a separate shell that never sees its pid.
    if [ -e /dev/dri/card0 ]; then
        (
            # Hold the device open via our own fd
            exec 3>/dev/dri/card0
            echo "DRM keepalive: holding /dev/dri/card0 (pid $$)"
            # Wait until helix-screen has the device open, or timeout
            elapsed=0
            while [ "$elapsed" -lt 30 ]; do
                for pid_dir in /proc/[0-9]*/fd; do
                    pid=$(echo "$pid_dir" | sed 's|/proc/\([0-9]*\)/fd|\1|')
                    comm=$(cat "/proc/$pid/comm" 2>/dev/null) || continue
                    case "$comm" in
                        helix-screen)
                            if readlink "$pid_dir"/* 2>/dev/null | grep -q '/dev/dri/card0'; then
                                echo "DRM keepalive: helix-screen (pid $pid) has /dev/dri/card0, releasing"
                                exit 0
                            fi
                            ;;
                    esac
                done
                sleep 1
                elapsed=$((elapsed + 1))
            done
            echo "DRM keepalive: timeout after 30s, releasing"
        ) &
        echo "DRM keepalive: background process PID $!"
    fi

    # Kill stock UI processes only. unisrv (proprietary camera/MQTT daemon
    # handling Klipper's TIMELAPSE_START) and lmd (its supervisor) are NOT UIs
    # and must keep running for timelapse to work. Killing lmd permanently
    # disables camera RPC until reboot: lmd has no supervisor of its own and
    # its init script only starts it at boot.
    # NOTE: Do NOT call /etc/init.d/S99screen stop — on the U1, S99screen is
    # patched to delegate to helixscreen.init, which would cause infinite recursion.
    for ui in gui snapmaker-ui snapmaker-screen KlipperScreen klipperscreen; do
        if command -v killall >/dev/null 2>&1; then
            killall "$ui" 2>/dev/null || true
        else
            for pid in $(pidof "$ui" 2>/dev/null); do
                kill "$pid" 2>/dev/null || true
            done
        fi
    done

    # Kill python-based KlipperScreen if running
    # shellcheck disable=SC2009
    for pid in $(ps aux 2>/dev/null | grep -E 'python.*screen\.py' | grep -v grep | awk '{print $2}'); do
        echo "Killing KlipperScreen python process (PID $pid)"
        kill "$pid" 2>/dev/null || true
    done

    # Brief pause to let processes settle
    sleep 1
}

# The U1 display backlight is managed by the kernel/hardware.
platform_enable_backlight() {
    return 0
}

# Moonraker's init script, for bin/helix-moonraker-service.sh: S61moonraker starts
# it at boot, after S60klipper, and nothing restarts it when it dies.
platform_moonraker_init_script() {
    echo /etc/init.d/S61moonraker
}

# The U1's SysV init starts Klipper/Moonraker (S60klipper/S61moonraker) before
# our S99 launcher, so they should be available by the time HelixScreen starts.
platform_wait_for_services() {
    return 0
}

# The firmware init script that starts lmd (camera/MQTT supervisor): whichever
# /etc/init.d/S* script launches /usr/bin/lmd. Stock 2.1.x and paxx both start
# it from S90lmd, but finding it by content keeps a renamed or renumbered
# script working. Empty when none does.
_helix_lmd_init_script() {
    _initd="${HELIX_INITD_DIR:-/etc/init.d}"
    for _s in "$_initd"/S*; do
        [ -f "$_s" ] || continue
        [ -x "$_s" ] || continue
        if grep -q '/usr/bin/lmd' "$_s" 2>/dev/null; then
            echo "$_s"
            return 0
        fi
    done
    return 0
}

# Ensure lmd is running. It is started once at boot with no auto-restart
# wrapper, so if it dies, Klipper's TIMELAPSE_START hits a 5-second MQTT timeout
# and pauses the print. The firmware's own init script restarts it, so lmd gets
# exactly the environment boot gives it (cgroup, limits, the firmware's camera
# hooks) on stock and paxx alike. It runs as its own process: paxx's hooks may
# `exit`.
ensure_lmd_running() {
    if pidof lmd >/dev/null 2>&1; then
        return 0
    fi
    _lmd_init="$(_helix_lmd_init_script)"
    if [ -z "$_lmd_init" ]; then
        return 0
    fi
    echo "lmd not running — starting it via $_lmd_init"
    "$_lmd_init" start || true
}

# True (0) if the WiFi interface reports an associated/completed state.
_helix_wifi_connected() {
    wpa_cli -i "$HELIX_WIFI_IFACE" status 2>/dev/null | grep -q '^wpa_state=COMPLETED'
}

# Synchronously push the saved network into wpa_supplicant. Idempotent and safe
# to call repeatedly: returns 0 if it applied (or the link was already up), 1 if
# there was nothing to apply (no saved config, no wpa_cli, or empty credentials).
_helix_wifi_apply_saved() {
    [ -f "$HELIX_SAVED_WPA" ] || return 1
    command -v wpa_cli >/dev/null 2>&1 || return 1

    _ssid=$(grep 'ssid=' "$HELIX_SAVED_WPA" | head -1 | sed 's/.*ssid="\(.*\)"/\1/')
    _psk=$(grep 'psk=' "$HELIX_SAVED_WPA" | head -1 | sed 's/.*psk="\(.*\)"/\1/')
    [ -n "$_ssid" ] && [ -n "$_psk" ] || return 1

    # Already connected — don't churn an up link.
    if _helix_wifi_connected; then
        return 0
    fi

    _netid=$(wpa_cli -i "$HELIX_WIFI_IFACE" add_network 2>/dev/null | tail -1)
    if [ -n "$_netid" ] && [ "$_netid" != "FAIL" ]; then
        wpa_cli -i "$HELIX_WIFI_IFACE" set_network "$_netid" ssid "\"$_ssid\"" >/dev/null 2>&1
        wpa_cli -i "$HELIX_WIFI_IFACE" set_network "$_netid" psk "\"$_psk\"" >/dev/null 2>&1
        wpa_cli -i "$HELIX_WIFI_IFACE" enable_network "$_netid" >/dev/null 2>&1
        wpa_cli -i "$HELIX_WIFI_IFACE" select_network "$_netid" >/dev/null 2>&1
        echo "WiFi: restoring saved network '$_ssid' (id=$_netid)"
    fi
    return 0
}

# Bring WiFi up INDEPENDENTLY of helix-screen's lifetime.
#
# The stock Snapmaker UI (which we replace) is what loads the user's saved WiFi
# credentials into wpa_supplicant at runtime. With the stock UI disabled, only
# we restore WiFi — and the old approach (one synchronous attempt in
# platform_pre_start) both raced wpa_supplicant/wlan0 at early boot AND coupled
# network recovery to helix's start path, so a momentary helix death stranded
# the device off-network and unreachable.
#
# So we spawn a DETACHED, idempotent worker that waits for the interface, then
# applies the saved network and retries until it associates. The worker outlives
# helix-screen (a `( ) &` grandchild reparented to init; the launcher's cleanup
# trap only killalls helix-* by name, not this sh worker), so the device stays
# reachable even if the UI dies. Returns immediately — never blocks boot.
ensure_wifi_associated() {
    [ -f "$HELIX_SAVED_WPA" ] || return 0
    command -v wpa_cli >/dev/null 2>&1 || return 0

    # Already up — nothing to do.
    if _helix_wifi_connected; then
        return 0
    fi

    # Single-flight: don't stack workers across the init + launcher pre_start
    # calls (both run platform_pre_start). A live worker owns HELIX_WIFI_FLAG.
    if [ -f "$HELIX_WIFI_FLAG" ] && kill -0 "$(cat "$HELIX_WIFI_FLAG" 2>/dev/null)" 2>/dev/null; then
        return 0
    fi

    (
        trap 'rm -f "$HELIX_WIFI_FLAG" 2>/dev/null || true' EXIT
        # Wait for wpa_supplicant's control interface (up to ~30s).
        _w=0
        while [ "$_w" -lt 30 ]; do
            wpa_cli -i "$HELIX_WIFI_IFACE" status >/dev/null 2>&1 && break
            sleep 1
            _w=$((_w + 1))
        done
        # Apply + verify, a few attempts.
        _try=0
        while [ "$_try" -lt 6 ]; do
            _helix_wifi_connected && break
            _helix_wifi_apply_saved
            sleep 3
            _try=$((_try + 1))
        done
    ) &
    echo $! > "$HELIX_WIFI_FLAG" 2>/dev/null || true
    return 0
}

# ── Root Access: keep SSH up the way the stock UI does ───────────────────────
#
# On stock firmware /etc/init.d/S50dropbear exits without starting dropbear on a
# retail build (`custom_misc vertype` is not "dbg") unless it is invoked as
# `start --force`. The stock UI is the only caller of --force: its Settings >
# Maintenance > Root Access toggle stores "open_root": 1 under "system" in
# gui_config.json, and at every startup it starts dropbear with --force when
# that is set. HelixScreen disables /usr/bin/gui, so without this hook SSH
# never comes back after a reboot.
#
# PAXX Extended Firmware comments that gate out of S50dropbear and decides SSH
# from its own `ssh:` setting, so the hook acts only while the gate is live.
HELIX_GUI_CONFIG="${HELIX_GUI_CONFIG:-/home/lava/printer_data/config/gui_config.json}"
HELIX_DROPBEAR_INIT="${HELIX_DROPBEAR_INIT:-/etc/init.d/S50dropbear}"

# True (0) when the stock UI's Root Access toggle is on. The stock UI writes a
# number and treats any nonzero value as on; `true` is accepted as well.
_root_access_enabled() {
    [ -f "$HELIX_GUI_CONFIG" ] || return 1
    tr -d ' \t\r\n' < "$HELIX_GUI_CONFIG" 2>/dev/null | \
        grep -Eq '"open_root":(true|-?[0-9]*[1-9])'
}

# Who keeps SSH up with the stock UI disabled. Prints one word:
#   ungated    S50dropbear has no live --force gate (PAXX, or no S50dropbear):
#              SSH does not depend on the stock UI, so nothing here is needed
#   no_config  gated, and gui_config.json is not where this hook reads it
#   off        gated, and Root Access is off
#   down       gated, Root Access on, dropbear not running
#   ok         gated, Root Access on, dropbear running
# The one rule both ensure_root_ssh and the installer's pre-flight
# (snapmaker-u1-setup-autostart.sh) act on.
u1_root_ssh_state() {
    if [ ! -f "$HELIX_DROPBEAR_INIT" ] || \
       ! grep -q '^[^#]*custom_misc vertype' "$HELIX_DROPBEAR_INIT" 2>/dev/null; then
        echo ungated
    elif [ ! -f "$HELIX_GUI_CONFIG" ]; then
        echo no_config
    elif ! _root_access_enabled; then
        echo off
    elif pidof dropbear >/dev/null 2>&1; then
        echo ok
    else
        echo down
    fi
}

# Start dropbear with --force when Root Access is on and it is not running.
# Idempotent; never fails the caller.
#
# When it still is not running afterwards, SSH is gone until something changes,
# and with the stock screen disabled SSH is how the user gets back to it. So
# say so loudly: syslog, this hook's output (the
# launcher log), and HELIX_U1_ROOT_SSH_DOWN=1, which the app turns into an
# on-screen notification. The launcher's own platform_pre_start call is the one
# whose environment reaches helix-screen, and it re-runs this check.
ensure_root_ssh() {
    # A status this function computes, never a setting: drop any inherited
    # value first, so only this run's check can set it.
    unset HELIX_U1_ROOT_SSH_DOWN
    [ "$(u1_root_ssh_state)" = down ] || return 0
    echo "Root Access is enabled: starting SSH (dropbear)"
    "$HELIX_DROPBEAR_INIT" start --force || true
    _ssh_wait=0
    while [ "$_ssh_wait" -lt "${HELIX_ROOT_SSH_WAIT:-2}" ]; do
        [ "$(u1_root_ssh_state)" = down ] || { unset _ssh_wait; return 0; }
        sleep 1
        _ssh_wait=$((_ssh_wait + 1))
    done
    unset _ssh_wait
    if [ "$(u1_root_ssh_state)" = down ]; then
        _ssh_msg="Root Access is on but SSH (dropbear) did not start: '$HELIX_DROPBEAR_INIT start --force' left no dropbear running"
        echo "$(date '+%Y-%m-%d %H:%M:%S') ERROR: $_ssh_msg" >&2
        if command -v logger >/dev/null 2>&1; then
            logger -p user.err -t helixscreen -- "$_ssh_msg" 2>/dev/null || true
        fi
        unset _ssh_msg
        export HELIX_U1_ROOT_SSH_DOWN="${HELIX_U1_ROOT_SSH_DOWN:-1}"
    fi
    return 0
}

# ── Service placement: run in the root cgroup, whoever starts us ─────────────
#
# The U1 caps services with cgroup v2 memory limits: the stock firmware puts
# Moonraker, nginx and the camera daemons in `apps`, and PAXX gives each of its
# own services an `ext/<name>` cgroup with a small memory.max (firmware-config
# 64M, fb-http 48M). A process inherits its parent's cgroup, so a HelixScreen
# restarted from one of those services lands under that service's cap: PAXX's
# Remote Screen toggle runs `S99fb-http restart` from firmware-config, and the
# app, its watchdog and fb-http then share 64M with firmware-config itself, and
# the cgroup's OOM killer takes the app (prestonbrown/helixscreen#2326).
# Boot starts the app from rcS in the root cgroup; every start goes back there.
HELIX_CGROUP_ROOT="${HELIX_CGROUP_ROOT:-/sys/fs/cgroup}"

platform_place_service() {
    _ps_cg=$(sed -n 's/^0:://p' "${HELIX_PROC_ROOT:-/proc}/$$/cgroup" 2>/dev/null)
    if [ -z "$_ps_cg" ] || [ "$_ps_cg" = / ] || [ ! -e "$HELIX_CGROUP_ROOT/cgroup.procs" ]; then
        unset _ps_cg
        return 0
    fi
    _ps_max=$(cat "$HELIX_CGROUP_ROOT$_ps_cg/memory.max" 2>/dev/null)
    if echo "$$" > "$HELIX_CGROUP_ROOT/cgroup.procs" 2>/dev/null; then
        _ps_msg="Left cgroup $_ps_cg (memory.max ${_ps_max:-unknown}) for the root cgroup"
    else
        _ps_msg="Could not leave cgroup $_ps_cg (memory.max ${_ps_max:-unknown}); starting under its limit"
    fi
    echo "$_ps_msg"
    if [ -n "${LOGFILE:-}" ]; then
        echo "[$(date '+%Y-%m-%d %H:%M:%S')] [helix-init] $_ps_msg" >> "$LOGFILE" 2>/dev/null
    fi
    unset _ps_cg _ps_max _ps_msg
    return 0
}

# ── Remote screen: serve the live UI to Mainsail/Fluidd ──────────────────────
#
# PAXX Extended Firmware ships a remote-screen tool, /usr/local/bin/fb-http.py,
# that serves the display over HTTP (127.0.0.1:8092, proxied by nginx's /screen/
# route into the [webcam gui] Moonraker slot). On firmware 1.4 the stock init
# started it from S99fb-http — but that is exactly the boot-glob script
# HelixScreen's autostart hijacks to launch HelixScreen instead, so under
# HelixScreen the remote screen never comes up.
#
# We start it from here instead. This hook runs on every HelixScreen start —
# i.e. on every boot, via the same hijacked init that already defeats the
# overlay boot-glob trap — so no separate (never-booting) S9x script is needed.
# We drive fb-http's DRM backend, which captures /dev/dri/card0 directly: that
# is the buffer HelixScreen renders to, so the remote view matches the panel
# with NO framebuffer mirroring (obviating the /dev/fb0 staleness problem — see
# docs/devel/printers/SNAPMAKER_U1_SUPPORT.md). Gated on the PAXX
# `web remote_screen` toggle so the firmware setting is honored.
HELIX_REMOTE_SCREEN_PID="${HELIX_REMOTE_SCREEN_PID:-/var/run/helix-remote-screen.pid}"
HELIX_FB_HTTP="${HELIX_FB_HTTP:-/usr/local/bin/fb-http.py}"
HELIX_FB_HTTP_HTML="${HELIX_FB_HTTP_HTML:-/usr/local/share/fb-http/html}"

# True (0) when the PAXX extended-firmware `web remote_screen` toggle is on.
# No toggle present (non-PAXX / older firmware) -> treat as disabled.
_remote_screen_enabled() {
    _cfg=""
    for _c in /oem/printer_data/config/extended/extended2.cfg \
              /home/lava/printer_data/config/extended/extended2.cfg; do
        [ -f "$_c" ] && { _cfg="$_c"; break; }
    done
    [ -n "$_cfg" ] || return 1
    [ -x /usr/local/bin/extended-config.py ] || return 1
    _rs=$(/usr/local/bin/extended-config.py get "$_cfg" web remote_screen false 2>/dev/null)
    case "$_rs" in [Tt][Rr][Uu][Ee]) return 0 ;; *) return 1 ;; esac
}

# Echo the backend-selection flags for the installed fb-http, or nothing.
#
# fb-http ships in two incompatible flavors:
#   - Newer builds (current PAXX Extended Firmware) expose a DRM backend
#     (--backend/--drm-device/--drm-wait) that captures /dev/dri/card0 — the
#     buffer HelixScreen renders to — directly, so the remote view matches the
#     panel with no framebuffer mirroring.
#   - Older/mainline builds (paxx12/screen-apps) register only
#     --port/--bind/--fb/--touch/--html-dir and read /dev/fb0.
# Passing the DRM flags to a build that lacks them makes argparse exit(2) before
# it binds :8092 — a silent dead feed. So probe the tool (its source advertises
# every flag it accepts) and only emit DRM flags when it actually supports them;
# otherwise fb-http falls back to its own fbdev default (/dev/fb0). Split out as
# a helper so the capability probe is unit-testable.
_remote_screen_backend_args() {
    if grep -q -- '--backend' "$HELIX_FB_HTTP" 2>/dev/null; then
        echo "--backend drm --drm-device /dev/dri/card0 --drm-wait 60"
    fi
}

# Most lines _remote_screen_log_filter writes per fb-http start.
HELIX_REMOTE_SCREEN_LOG_MAX="${HELIX_REMOTE_SCREEN_LOG_MAX:-200}"

# Copy fb-http's output (stdin) into the log file $1, keeping what explains a
# failed remote screen: its startup lines (which device it writes taps into),
# its errors (a touch write that fails) and any traceback. Each snapshot and
# each touch it serves is dropped, a message repeated back to back is written
# once, and after HELIX_REMOTE_SCREEN_LOG_MAX lines it writes one notice and
# nothing more, so one start adds a bounded amount to the file.
_remote_screen_log_filter() {
    _rsf_n=0
    _rsf_last=""
    while IFS= read -r _rsf_line; do
        case "$_rsf_line" in
            *"] Snapshot: "* | *"] Tap at ("* | *"] Touch down at ("* | *"] Touch up") continue ;;
        esac
        # fb-http stamps "[HH:MM:SS] message"; the copy carries a full date instead.
        _rsf_msg=${_rsf_line#\[[0-9][0-9]:[0-9][0-9]:[0-9][0-9]\] }
        [ "$_rsf_msg" = "$_rsf_last" ] && continue
        _rsf_last=$_rsf_msg
        if [ "$_rsf_n" -ge "$HELIX_REMOTE_SCREEN_LOG_MAX" ]; then
            if [ "$_rsf_n" -eq "$HELIX_REMOTE_SCREEN_LOG_MAX" ]; then
                echo "[$(date '+%Y-%m-%d %H:%M:%S')] [fb-http] further output dropped" >> "$1"
                _rsf_n=$((_rsf_n + 1))
            fi
            continue
        fi
        echo "[$(date '+%Y-%m-%d %H:%M:%S')] [fb-http] $_rsf_msg" >> "$1"
        _rsf_n=$((_rsf_n + 1))
    done
    unset _rsf_n _rsf_last _rsf_line _rsf_msg
}

# Start fb-http (idempotent). No-op if the tool is absent or the toggle is off.
start_remote_screen() {
    [ -f "$HELIX_FB_HTTP" ] || return 0
    _remote_screen_enabled || return 0
    # The mode fb-http runs in is a declaration, not a start side effect, so
    # it is decided and re-supplied ABOVE and INSIDE the already-running
    # early return: the init script fires platform_pre_start in a subshell
    # (side effects only), and the launcher's own call is the one whose
    # environment reaches helix-screen. Below the guard it would be supplied
    # only by the subshell and never re-supplied.
    #
    # A warm call re-declares the mode the RUNNING fb-http was started with,
    # recorded beside the pidfile, rather than re-probing whatever binary is
    # on disk now: fb-http can be replaced between the init subshell's start
    # and the launcher's call, and a build that gained --backend would flip
    # the probe, skip the fb0 export, and leave the running fbdev fb-http
    # reading an fb0 nothing mirrors — a silently frozen remote screen. No
    # record (a start that predates the record) conservatively exports the
    # mirror: an unneeded one costs a few writes, a missing one freezes the
    # feed.
    _rs_mode_file="${HELIX_REMOTE_SCREEN_PID}.mode"
    if [ -f "$HELIX_REMOTE_SCREEN_PID" ] && \
       kill -0 "$(cat "$HELIX_REMOTE_SCREEN_PID" 2>/dev/null)" 2>/dev/null; then
        if [ "$(cat "$_rs_mode_file" 2>/dev/null)" != "drm" ]; then
            export HELIX_REMOTE_SCREEN_FB0="${HELIX_REMOTE_SCREEN_FB0:-/dev/fb0}"
        fi
        unset _rs_mode_file
        return 0
    fi
    _rs_backend=$(_remote_screen_backend_args)
    # No DRM backend: fb-http reads /dev/fb0. HelixScreen renders into its own
    # DRM dumb buffer and never touches fb0, so fb0 would be stale — UNLESS the
    # in-app fb0 mailbox mirror is enabled. Export HELIX_REMOTE_SCREEN_FB0 so
    # helix-screen mirrors each rendered frame into /dev/fb0, making fb-http's
    # snapshot the live UI. Only on the fbdev path — the DRM branch captures
    # the real buffer directly and needs no mirror. See
    # docs/devel/printers/SNAPMAKER_U1_SUPPORT.md.
    if [ -z "$_rs_backend" ]; then
        export HELIX_REMOTE_SCREEN_FB0="${HELIX_REMOTE_SCREEN_FB0:-/dev/fb0}"
        echo fbdev > "$_rs_mode_file"
    else
        echo drm > "$_rs_mode_file"
    fi
    if [ -n "$_rs_backend" ]; then
        # --drm-wait lets fb-http wait for the DRM device to be ready, so it is
        # safe to launch here (before helix-screen becomes DRM master); capture
        # is read-only and does not contend for DRM master.
        echo "Remote screen: starting fb-http (DRM capture of /dev/dri/card0) on 127.0.0.1:8092"
    else
        echo "Remote screen: starting fb-http (fbdev /dev/fb0) + in-app fb0 mirror on 127.0.0.1:8092"
    fi
    # fb-http is a long-lived daemon (whole UI session) and Mainsail/Fluidd poll
    # /screen/ continuously, so its raw per-request logging is unbounded. On the
    # U1 /tmp is tmpfs, and an unbounded log there starves Klipper: the failure
    # mode that filled tmpfs with 498 MB of stray output on this platform (see
    # docs/devel/LOGGING.md and the LOGFILE tmpfs guard in config/helixscreen.init).
    # Its output therefore goes through _remote_screen_log_filter into the
    # launcher log (which debug bundles collect), bounded per start, or to
    # /dev/null when there is no launcher log to write.
    _rs_out=/dev/null
    _rs_fifo=""
    _rs_filter_pid=""
    if [ -n "${LOGFILE:-}" ] && touch "$LOGFILE" 2>/dev/null; then
        _rs_fifo="${HELIX_REMOTE_SCREEN_PID}.fifo"
        rm -f "$_rs_fifo"
        if mkfifo "$_rs_fifo" 2>/dev/null; then
            # Ends at EOF, when fb-http exits.
            _remote_screen_log_filter "$LOGFILE" >/dev/null 2>&1 < "$_rs_fifo" &
            _rs_filter_pid=$!
            _rs_out="$_rs_fifo"
        else
            _rs_fifo=""
        fi
    fi
    #
    # $_rs_backend is deliberately unquoted so it word-splits into flags (or
    # vanishes when empty); it is a fixed internal string, never user input.
    if ! start-stop-daemon -S -b -m -p "$HELIX_REMOTE_SCREEN_PID" -x /bin/sh -- -c \
        "exec /usr/bin/python3 $HELIX_FB_HTTP --bind 127.0.0.1 --port 8092 $_rs_backend --html-dir $HELIX_FB_HTTP_HTML >$_rs_out 2>&1"; then
        if [ -n "$_rs_fifo" ]; then
            # Unlink before signaling so a filter that has not called open() yet
            # sees ENOENT rather than blocking for a writer, and one already
            # blocked in open() wakes on SIGTERM.
            rm -f "$_rs_fifo"
            if [ -n "$_rs_filter_pid" ]; then
                kill "$_rs_filter_pid" 2>/dev/null || true
                wait "$_rs_filter_pid" 2>/dev/null || true
            fi
        fi
    fi
    unset _rs_out _rs_fifo _rs_filter_pid
    unset _rs_backend _rs_mode_file
}

# Stop fb-http if we started it.
#
# If fb-http exits on its own before we stop (startup failure/crash), the pidfile
# goes stale and its PID may be recycled to an unrelated process. `start-stop-daemon
# -K -p` matches the pidfile ALONE, so it would then TERM whatever now owns that PID.
# `--exec`/`--name` are unreliable here (we exec python3 through a /bin/sh wrapper,
# so the running comm/exe is python3, not fb-http), so we verify the process's
# cmdline still references fb-http before signaling, and always clear the pidfile.
stop_remote_screen() {
    if [ -f "$HELIX_REMOTE_SCREEN_PID" ]; then
        _rs_pid=$(cat "$HELIX_REMOTE_SCREEN_PID" 2>/dev/null)
        _fb_name=$(basename "$HELIX_FB_HTTP")
        if [ -n "$_rs_pid" ] && kill -0 "$_rs_pid" 2>/dev/null && \
           tr '\0' ' ' < "/proc/$_rs_pid/cmdline" 2>/dev/null | grep -qF "$_fb_name"; then
            start-stop-daemon -K -p "$HELIX_REMOTE_SCREEN_PID" -s TERM 2>/dev/null || \
                kill -TERM "$_rs_pid" 2>/dev/null || true
        fi
        rm -f "$HELIX_REMOTE_SCREEN_PID" "${HELIX_REMOTE_SCREEN_PID}.mode" \
            "${HELIX_REMOTE_SCREEN_PID}.fifo"
        unset _rs_pid _fb_name
    else
        pkill -f "$HELIX_FB_HTTP" 2>/dev/null || true
        rm -f "${HELIX_REMOTE_SCREEN_PID}.mode" "${HELIX_REMOTE_SCREEN_PID}.fifo"
    fi
}

platform_pre_start() {
    # Cache and logs live beside the payload, never inside it. The install root
    # is what an update replaces, and not only by our own hand: a Moonraker
    # `type: web` entry does shutil.rmtree(path) before extracting. Anything
    # under it goes on every update - logs vanish exactly when someone needs
    # them, and the thumbnail cache is rebuilt from nothing.
    export HELIX_CACHE_DIR="${HELIX_CACHE_DIR:-/userdata/helixscreen-state/cache}"
    # Force DRM device — skip auto-detection which may race with connector state
    export HELIX_DRM_DEVICE="${HELIX_DRM_DEVICE:-/dev/dri/card0}"

    # Recover the camera supervisor if it is not running. No-op when lmd is
    # already alive.
    ensure_lmd_running

    # Bring WiFi up independently of helix-screen's lifetime (detached worker).
    # Must NOT block boot or strand the device if helix later dies.
    ensure_wifi_associated

    # Start SSH when the stock Root Access toggle is on (no-op otherwise).
    ensure_root_ssh

    # Serve the live UI to Mainsail/Fluidd via the firmware's fb-http tool when
    # the PAXX `web remote_screen` toggle is on (no-op otherwise).
    start_remote_screen

    # Stock firmware: tell the app where the restore trigger goes, which is
    # what offers Settings > System > Restore Stock Screen. The boot delegate
    # autostart installs over S99input-event-daemon acts on that file at boot
    # (snapmaker-u1-setup-autostart.sh step 4c). PAXX firmware has its own way
    # back to its screen.
    if [ "$(u1_root_ssh_state)" != ungated ]; then
        export HELIX_U1_RESTORE_TRIGGER="${HELIX_U1_RESTORE_TRIGGER:-/home/lava/printer_data/config/helixscreen-restore-stock}"
    fi

    # Opt into the launcher's boot-time respawn self-heal (busybox init does
    # not respawn S99 children). Supplied here, not at file scope: the init
    # script sources this file, and a file-scope export would outrank
    # helixscreen.env when the launcher inherits it.
    export HELIX_BOOT_RESPAWN_MAX="${HELIX_BOOT_RESPAWN_MAX:-3}"

    return 0
}

platform_post_stop() {
    # Stop the remote-screen server we started in platform_pre_start.
    stop_remote_screen

    # Do NOT restart /usr/bin/gui — the stock Snapmaker UI takes ownership of
    # wpa_supplicant on launch and drops the active WiFi connection, breaking
    # SSH and any in-flight install/update mid-stream (issue #797). Leaving the
    # display blank during stop is preferable to wedging the network. The stock
    # UI is restored by the uninstaller when the user explicitly removes us.
    return 0
}
