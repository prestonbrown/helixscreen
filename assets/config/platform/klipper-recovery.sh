#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Per-platform Klipper deep-recovery script: the body of
# <install root>/bin/helix-recover.sh, which PrinterRecoveryService runs when
# klippy_uds is dead and printer.firmware_restart cannot proxy a recovery.
#
# The table ships in the payload, beside the platform hooks, so both writers
# use the one copy: the installer (scripts/lib/installer/recovery.sh) on every
# install and update, and config/restore-user-config.sh after Moonraker's
# type:web update rmtree()s the payload root and the script with it.
#
# Sourced, never run. POSIX sh: BusyBox ash and dash both source it.
#
# Each helix_recover_script_* function emits a stand-alone POSIX-sh script
# that fully restarts the platform's klippy and any host-side MCU daemons.
# Exit 0 = recovery launched (the platform's own init script handles the
# rest); non-zero = helix-screen reports the restart as failed.

# Common header — used at the top of every emitted script.
_helix_recover_script_header() {
    cat <<'EOF'
#!/bin/sh
# HelixScreen deep-recovery (managed). See:
# https://github.com/prestonbrown/helixscreen/blob/main/assets/config/platform/klipper-recovery.sh
#
# Invoked by PrinterRecoveryService::run_local_recovery() when klippy_uds is
# unreachable and printer.firmware_restart can't proxy a recovery. Do not
# edit by hand: re-install HelixScreen to regenerate.
set -u
EOF
}

# Creality K2 series (K2 Plus / K2 Pro / K2 Max). Two host-side processes:
# klippy.py and klipper_mcu (rpi virtual MCU bridging the RS-485 to CFS).
# Bouncing klipper_mcu first clears the rpi-MCU-shutdown that traps
# FIRMWARE_RESTART after a CFS fault (key298).
helix_recover_script_k2() {
    _helix_recover_script_header
    cat <<'EOF'
/etc/init.d/klipper_mcu restart
sleep 2
exec /etc/init.d/klipper restart
EOF
}

# Snapmaker U1 (single-extruder, aarch64 Debian, BusyBox init). S60klipper
# bounces both klippy_mcu (/home/lava/firmware_MCU/klippy_mcu) and the python
# klippy host, and uses lava_io to power-cycle the MAIN_MCU and HEAD_MCU rails.
# Verified live 2026-05-13.
helix_recover_script_snapmaker_u1() {
    _helix_recover_script_header
    cat <<'EOF'
exec /etc/init.d/S60klipper restart
EOF
}

# Creality K1 / K1C / K1 Max (stock + Guilouz). Same klippy_mcu + klipper_service
# split as K2 but with the SXX prefixes that Creality's BusyBox init expects.
helix_recover_script_k1() {
    _helix_recover_script_header
    cat <<'EOF'
/etc/init.d/S57klipper_mcu restart
sleep 2
exec /etc/init.d/S55klipper_service restart
EOF
}

# Elegoo Centauri Carbon (COSMOS firmware, armv7l). Single klippy process,
# no host-side mcu daemon. Init script handles a 10s SIGKILL fallback itself.
helix_recover_script_cc1() {
    _helix_recover_script_header
    cat <<'EOF'
exec /etc/init.d/klipper restart
EOF
}

# FlashForge AD5M family (klipper_mod / ZMOD / ForgeX). Three community
# firmwares with different klipper-start mechanisms — probe at runtime since
# the script is generated once per install but the user can switch firmwares
# without re-running helix-screen's installer.
helix_recover_script_ad5m() {
    _helix_recover_script_header
    cat <<'EOF'
if [ -x /opt/config/mod/.shell/restart_klipper.sh ]; then
    exec /opt/config/mod/.shell/restart_klipper.sh
fi
if [ -x /etc/init.d/S55klipper_service ]; then
    exec /etc/init.d/S55klipper_service restart
fi
if [ -x /root/printer_software/klipper/scripts/klipper-restart.sh ]; then
    exec /root/printer_software/klipper/scripts/klipper-restart.sh
fi
echo "helix-recover: no known klipper restart mechanism on this FlashForge firmware" >&2
exit 1
EOF
}

# Return the script body for @1, or empty when that host needs no local helper
# (firmware_restart is sufficient). @1 is the installer's platform or the
# platform hook key restore-user-config.sh reads from config/.platform_hook:
# the two are the same name except for the FlashForge firmware suffixes.
helix_recover_script_for_platform() {
    case "$1" in
        k2)           helix_recover_script_k2 ;;
        k1)           helix_recover_script_k1 ;;
        cc1)          helix_recover_script_cc1 ;;
        ad5m|ad5m-*|ad5x|ad5x-*) helix_recover_script_ad5m ;;
        snapmaker-u1) helix_recover_script_snapmaker_u1 ;;
        # pi / pi32 / x86: stock systemd Klipper — `machine.services.restart`
        # works because moonraker.conf has `provider: systemd_*`. Frontend
        # never reaches the local-recovery branch.
        *) : ;;
    esac
}

# write_recovery_script <install_dir> <platform or hook key> [sudo prefix]
# Write <install_dir>/bin/helix-recover.sh for that host, executable. Returns 0
# having written nothing when the host needs no helper, 1 on bad arguments or a
# failed write. A re-run with the same key rewrites identical content.
write_recovery_script() {
    _wrs_dir="$1"
    _wrs_key="$2"
    _wrs_fs="${3:-}"
    [ -n "$_wrs_dir" ] && [ -n "$_wrs_key" ] || return 1
    _wrs_body=$(helix_recover_script_for_platform "$_wrs_key")
    [ -n "$_wrs_body" ] || return 0
    _wrs_script="$_wrs_dir/bin/helix-recover.sh"
    $_wrs_fs mkdir -p "$_wrs_dir/bin" || return 1
    printf '%s\n' "$_wrs_body" | $_wrs_fs tee "$_wrs_script" >/dev/null || return 1
    $_wrs_fs chmod +x "$_wrs_script" || return 1
}
