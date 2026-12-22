#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for fix_ad5m_klipper_config() in platform.sh
# Verifies the AD5M screw_thread fixup is safe and correct.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Reset globals
    KLIPPER_USER=""
    KLIPPER_HOME=""
    AD5M_FIRMWARE=""
    INSTALL_DIR="/opt/helixscreen"
    SUDO=""

    # Source platform.sh
    unset _HELIX_PLATFORM_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/platform.sh"

    # Create fake config directory
    KLIPPER_HOME="$BATS_TEST_TMPDIR"
    mkdir -p "$KLIPPER_HOME/printer_data/config"
}

# Helper: create a printer.base.cfg with screws_tilt_adjust
_create_config() {
    local screw_thread="${1:-CW-M4}"
    cat > "$KLIPPER_HOME/printer_data/config/printer.base.cfg" << EOF
[printer]
kinematics: corexy

[screws_tilt_adjust]
screw1: -94, -94
screw1_name: Left Near
screw_thread: ${screw_thread}
EOF
}

@test "only an ad5m on klipper_mod is touched" {
    local cfg="$KLIPPER_HOME/printer_data/config/printer.base.cfg" plat firmware
    _create_config "CW-M4"
    while IFS='|' read -r plat firmware; do
        platform="$plat" AD5M_FIRMWARE="$firmware"
        [ -n "$plat" ] || unset platform
        run fix_ad5m_klipper_config
        [ "$status" -eq 0 ] && grep -q 'screw_thread: CW-M4' "$cfg" || fail "platform='$plat' firmware=$firmware: $output"
    done <<'EOF'
pi|klipper_mod
ad5m|forge_x
ad5m|zmod
|klipper_mod
EOF
    rm -rf "$KLIPPER_HOME/printer_data/config"
    platform=ad5m AD5M_FIRMWARE=klipper_mod
    run fix_ad5m_klipper_config
    [ "$status" -eq 0 ] || fail "no config dir: $output"
}

@test "klipper_mod's CW-M4 becomes CCW-M4, backed up first, and a second run changes nothing" {
    local cfg="$KLIPPER_HOME/printer_data/config/printer.base.cfg"
    _create_config "CW-M4"
    echo "# CCW-M4 is the right value for these screws" >> "$cfg"
    platform="ad5m" AD5M_FIRMWARE="klipper_mod"

    run fix_ad5m_klipper_config
    [ "$status" -eq 0 ]
    run fix_ad5m_klipper_config
    [ "$status" -eq 0 ]

    [ "$(grep '^screw_thread' "$cfg")" = "screw_thread: CCW-M4" ]
    grep -q 'screw_thread: CW-M4' "$cfg.pre-helix"
}

@test "does not overwrite existing backup" {
    _create_config "CW-M4"
    echo "original backup" > "$KLIPPER_HOME/printer_data/config/printer.base.cfg.pre-helix"
    platform="ad5m"
    AD5M_FIRMWARE="klipper_mod"
    run fix_ad5m_klipper_config
    [ "$status" -eq 0 ]
    # Backup should still be the original, not overwritten
    grep -q 'original backup' "$KLIPPER_HOME/printer_data/config/printer.base.cfg.pre-helix"
}

@test "a config that needs no fix is left byte-identical, with no backup" {
    local cfg="$KLIPPER_HOME/printer_data/config/printer.base.cfg" section thread before
    platform="ad5m" AD5M_FIRMWARE="klipper_mod"
    while read -r section thread; do
        printf '[printer]\nkinematics: corexy\n\n[%s]\nscrew_thread: %s\n' "$section" "$thread" > "$cfg"
        before=$(cat "$cfg")
        run fix_ad5m_klipper_config
        [ "$status" -eq 0 ] && [ "$(cat "$cfg")" = "$before" ] && [ ! -e "$cfg.pre-helix" ] ||
            fail "[$section] $thread was touched: $output"
    done <<'EOF'
screws_tilt_adjust CCW-M4
screws_tilt_adjust CW-M3
screws_tilt_adjust CW-M5
some_other_section CW-M4
EOF
}

# Edge cases

@test "handles config in printer.cfg (not printer.base.cfg)" {
    # No printer.base.cfg, section is in printer.cfg
    cat > "$KLIPPER_HOME/printer_data/config/printer.cfg" << 'EOF'
[screws_tilt_adjust]
screw1: -94, -94
screw_thread: CW-M4
EOF
    platform="ad5m"
    AD5M_FIRMWARE="klipper_mod"
    run fix_ad5m_klipper_config
    [ "$status" -eq 0 ]
    grep -q 'screw_thread: CCW-M4' "$KLIPPER_HOME/printer_data/config/printer.cfg"
}
