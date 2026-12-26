#!/bin/sh
# scripts/lib/installer/recovery.sh
# Per-platform deep-recovery script installation.
#
# When the user clicks "Firmware Restart" on a HelixScreen co-hosted with
# Klipper, PrinterRecoveryService::recover() tries (in order):
#   1. printer.firmware_restart — works when klippy_uds is alive
#   2. $INSTALL_DIR/bin/helix-recover.sh — local exec, works even when klippy is dead
#   3. machine.services.restart klipper — last resort on systemd hosts
#
# Step 2 is what this file installs. We can't use Moonraker's `[shell_command
# helix_recover]` config block — upstream Moonraker doesn't actually parse such
# sections (shell_command.py is a library used by machine/power/webcam, not a
# user-config consumer). The early v0.99.5x K2 snippet was silently dead code;
# remove_legacy_moonraker_block() strips it from already-installed K2 confs on
# next upgrade.
#
# Platforms that don't need this (stock Pi/RatOS, x86 dev) get nothing — the
# frontend's step 1 or 3 already covers them via systemd_dbus/systemd_cli.

# Re-source guard
[ -n "${_HELIX_RECOVERY_SOURCED:-}" ] && return 0
_HELIX_RECOVERY_SOURCED=1

# The per-platform bodies and the writer live in the payload
# (assets/config/platform/klipper-recovery.sh), so restore-user-config.sh can
# write the same script back after a type:web update. Sourced on first use:
# the bundled install.sh loads before the payload it installs exists.
# HELIX_RECOVERY_LIB overrides the path for tests.
_helix_recovery_lib() {
    local lib="${HELIX_RECOVERY_LIB:-${INSTALL_DIR:-}/assets/config/platform/klipper-recovery.sh}"
    if [ ! -f "$lib" ]; then
        log_warn "Klipper recovery table not found at $lib"
        return 1
    fi
    # shellcheck disable=SC1090  # payload path
    . "$lib"
}

# Write $install_dir/bin/helix-recover.sh for the platform. Idempotent: a
# re-run with the same platform produces byte-identical output and overwrites
# the existing file (so a recovery.sh edit on the dev side propagates on the
# next upgrade).
install_recovery_script() {
    local install_dir="$1"
    local platform="$2"
    local fs="${3:-}"   # `sudo` prefix if needed, "" otherwise — match moonraker.sh idiom

    [ -z "$install_dir" ] && return 1
    [ -z "$platform" ] && return 1
    _helix_recovery_lib || return 1

    if [ -z "$(helix_recover_script_for_platform "$platform")" ]; then
        log_info "No local recovery script needed for platform: $(platform_label "$platform")"
        return 0
    fi
    write_recovery_script "$install_dir" "$platform" "$fs" || return 1
    log_success "Installed helix-recover.sh for $(platform_label "$platform") → $install_dir/bin/helix-recover.sh"
}

# Remove the local recovery script on uninstall. No-op when absent.
# UNCALLED_OK: the uninstall path deletes the whole install tree
# (remove_installation does `rm -rf "$INSTALL_DIR"`), which takes
# bin/helix-recover.sh with it. Kept as the targeted removal for a caller that
# wants to drop only the recovery script; covered by test_recovery_script.bats.
remove_recovery_script() {
    local install_dir="$1"
    local fs="${2:-}"
    local script="$install_dir/bin/helix-recover.sh"
    [ -f "$script" ] || return 0
    $fs rm -f "$script"
    log_success "Removed $script"
}

# Strip the legacy [shell_command helix_recover] block from moonraker.conf.
# Early v0.99.5x K2 installs got this block; it was always silently dead since
# Moonraker upstream doesn't parse [shell_command name] sections. Sweeping it
# on every install keeps existing K2 confs clean as users upgrade.
remove_legacy_moonraker_block() {
    local conf="$1"
    local fs="${2:-}"
    [ -f "$conf" ] || return 0
    grep -q '^\[shell_command helix_recover\]' "$conf" 2>/dev/null || return 0

    log_info "Removing legacy [shell_command helix_recover] from $conf (dead block)"
    local tmp
    tmp=$(mktemp)
    awk '
        /^\[shell_command helix_recover\]/ { skip=1; next }
        skip && /^\[/ { skip=0 }
        !skip { print }
    ' "$conf" > "$tmp"
    $fs cp "$tmp" "$conf"
    rm -f "$tmp"
}

# High-level installer entry point — drop-in companion to
# configure_moonraker_updates() in moonraker.sh. Call from main install flow
# AFTER install_files (so $INSTALL_DIR/bin/ exists) and AFTER
# configure_moonraker_updates (so moonraker.conf exists for the legacy sweep).
#
# Reads: INSTALL_DIR, SUDO. Calls find_moonraker_conf() / file_sudo().
configure_local_recovery() {
    local platform="$1"

    # The community K2 image runs Klipper under systemd, where
    # machine.services.restart works and the stock K2 init scripts the
    # helper restarts are absent. Stock systemd platforms (pi/pi32/x86) get
    # no helper either; the legacy block below is swept everywhere.
    if ! image_ships_helixscreen_units "$platform" && _helix_recovery_lib &&
        [ -n "$(helix_recover_script_for_platform "$platform")" ]; then
        log_info "Configuring local recovery script..."
        install_recovery_script "${INSTALL_DIR}" "$platform" "${SUDO:-}" || true
    fi

    # Migration sweep: strip the dead [shell_command helix_recover] block from
    # any existing moonraker.conf. Runs on every platform so K2 users upgrading
    # past v0.99.61 lose the stale block on the next install pass.
    local conf
    conf=$(find_moonraker_conf 2>/dev/null)
    if [ -n "$conf" ]; then
        local fs
        fs=$(file_sudo "$conf")
        remove_legacy_moonraker_block "$conf" "$fs"
    fi
}

# Backward-compat shim — an older main.sh calls this name. Keep it
# until the next bundle so callers that pulled an older install.sh keep
# working through the upgrade.
# UNCALLED_OK: deliberate compatibility alias for configure_local_recovery(),
# which is what main.sh calls now.
configure_moonraker_recovery() {
    configure_local_recovery "$@"
}
