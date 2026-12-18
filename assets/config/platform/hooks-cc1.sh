#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Boot-time self-heal of the COSMOS gui-switcher hijack.
#
# COSMOS replaces the squashfs rootfs via SWUpdate on upgrade but does NOT touch
# /data (which backs the /etc overlay where our sibling wrappers live). A future
# COSMOS migration could still clobber a wrapper in the overlay, restoring the
# stock grumpyscreen/guppyscreen/atomscreen init script. If that happens,
# gui-switcher would launch the stock UI instead of delegating to HelixScreen.
#
# This re-asserts every missing/clobbered wrapper on each boot. It is the runtime
# twin of the installer's _install_cc1_sibling_wrapper (competing_uis.sh) but is
# fully SELF-CONTAINED: hooks.sh is deployed standalone to ${INSTALL_DIR} and
# cannot source installer-lib files at runtime.
#
# Survivability: this hook lives at ${INSTALL_DIR}/platform/hooks.sh, deployed
# from /user-resource (ext4, not part of the squashfs rootfs SWUpdate replaces),
# and is sourced by /etc/init.d/helixscreen on every start. So the self-heal code
# itself survives upgrades, and runs before the UI launches.
#
# Idempotent and conservative: only acts on a sibling when the live init script
# LACKS the HELIXSCREEN_WRAPPER marker AND a .helix-bak backup already exists
# (i.e. the installer wrapped it once, then something restored the stock file).
# It never creates a fresh backup here — initial backup/wrap is the installer's
# job; this only repairs an existing hijack. CC1-guarded by /usr/bin/update-cosmos.
helix_platform_reassert_wrappers() {
    # CC1/COSMOS only — presence of the COSMOS updater is the device fingerprint.
    [ -x /usr/bin/update-cosmos ] || return 0

    # Underscore-prefixed rather than `local`, which POSIX sh does not define.
    # This file is SOURCED by the init script, so bare names would leak into its
    # namespace; the prefix plus the unset below keeps that contained.
    for _helix_s in grumpyscreen guppyscreen atomscreen; do
        _helix_target="/etc/init.d/${_helix_s}"
        _helix_backup="/etc/init.d/${_helix_s}.helix-bak"

        # Only repair siblings the installer already hijacked (backup present).
        [ -e "$_helix_backup" ] || continue
        # Already wrapped — nothing to repair.
        if grep -q "HELIXSCREEN_WRAPPER" "$_helix_target" 2>/dev/null; then
            continue
        fi

        echo "Re-asserting HelixScreen wrapper for /etc/init.d/${_helix_s} (clobbered by upgrade)"
        cat > "$_helix_target" <<'WRAPPER_EOF'
#!/bin/sh
# HELIXSCREEN_WRAPPER (do not remove this marker — used for idempotency)
# Re-asserted at boot by hooks-cc1.sh after a COSMOS upgrade clobbered the
# overlay copy. Delegates gui-switcher's launch to HelixScreen's init script.
# Original UI preserved at <name>.helix-bak and restored by the uninstaller.
exec /etc/init.d/helixscreen "$@"
WRAPPER_EOF
        chmod +x "$_helix_target" 2>/dev/null || true
    done
    unset _helix_s _helix_target _helix_backup
}


# Moonraker's init script, for bin/helix-moonraker-service.sh: COSMOS starts and
# stops Moonraker through it (rc6.d/K04moonraker links to it).
platform_moonraker_init_script() {
    echo /etc/init.d/moonraker
}

platform_pre_start() {
    # /user-resource is the 6.3 GB ext4 partition. / is a read-only squashfs and
    # has no /opt at all, so a cache rooted there is not merely unwritable: it is
    # skipped by every rung of the cascade down to /tmp, which is tmpfs carved out
    # of 117 MB of system RAM. The thumbnail cache alone is allowed 20 MB.
    # Cache and logs live beside the payload, never inside it. The install root
    # is what an update replaces, and not only by our own hand: a Moonraker
    # `type: web` entry does shutil.rmtree(path) before extracting. Anything
    # under it goes on every update - logs vanish exactly when someone needs
    # them, and the thumbnail cache is rebuilt from nothing.
    export HELIX_CACHE_DIR="${HELIX_CACHE_DIR:-/user-resource/helixscreen-state/cache}"

    # Let the COSMOS gui-switcher actually stop HelixScreen. The stock resonance
    # macro (_CALIBRATE_ALL_STEP_2) runs GUI_STOP -> `gui-switcher stop` before
    # SHAPER_CALIBRATE to free RAM/CPU on this 128 MB box — without it, klippy
    # swap-thrashes during the accelerometer FFT and throws "Timer Too Close".
    # gui-switcher stops the GUI via `start-stop-daemon -K -p /var/run/gui.pid`,
    # so helix-watchdog advertises its own PID there (it is the process that
    # supervises the whole launcher->watchdog->helix-screen tree and can reap it
    # on SIGTERM). Opt-in via this env var so only CC1/COSMOS is affected.
    export HELIX_GUI_PIDFILE="${HELIX_GUI_PIDFILE:-/var/run/gui.pid}"

    # Repair any sibling gui-switcher wrapper a COSMOS upgrade clobbered in the
    # /etc overlay, so the next boot still hands the framebuffer to HelixScreen.
    # Runs before the UI launches; idempotent and CC1-guarded internally.
    helix_platform_reassert_wrappers

    # Logging policy: write to flash (/user-resource is ext4 with ~4 GB free),
    # NOT to /tmp. /tmp here is tmpfs backed by ~56 MiB shared RAM, and CC1
    # memory is tight — even moderate log volume there steals RAM from the UI.
    # /board-resource is also flash but small (~100 MiB, shared with Klipper);
    # /user-resource is the right place for app logs on this device.
    #
    # Rotation is constrained tighter than the spdlog default (5 MiB × 3 =
    # ~15 MiB) because helix logs are tiny at WARN/INFO and we don't want
    # surprise growth on flash. 1 MiB × 3 = ~3 MiB cap gives months of
    # headroom at normal levels.
    export HELIX_LOG_DEST="${HELIX_LOG_DEST:-file}"
    export HELIX_LOG_FILE="${HELIX_LOG_FILE:-/user-resource/helixscreen-state/logs/helix.log}"
    export HELIX_LOG_ROTATE_BYTES="${HELIX_LOG_ROTATE_BYTES:-1048576}"
    export HELIX_LOG_ROTATE_FILES="${HELIX_LOG_ROTATE_FILES:-3}"
    mkdir -p "/user-resource/helixscreen-state/logs" 2>/dev/null || true

    return 0
}
