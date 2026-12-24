#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for snapmaker-u1-setup-autostart.sh (display takeover) across PAXX
# Extended Firmware 1.3 and 1.4 AND stock Snapmaker firmware, plus the matching
# uninstall restore block.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    log_info() { echo "INFO: $*"; }
    log_warn() { echo "WARN: $*"; }
    log_success() { echo "OK: $*"; }
    export -f log_info log_warn log_success

    export MOCK_ROOT="$BATS_TEST_TMPDIR/u1"
    mkdir -p "$MOCK_ROOT/oem" "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/usr/bin"

    # The deploy dir must hold an executable config/helixscreen.init or the
    # autostart script bails out early.
    export DEPLOY_DIR="$BATS_TEST_TMPDIR/deploy"
    mkdir -p "$DEPLOY_DIR/config"
    cat > "$DEPLOY_DIR/config/helixscreen.init" <<'EOF'
#!/bin/sh
echo "helixscreen init $1"
EOF
    chmod +x "$DEPLOY_DIR/config/helixscreen.init"

    # Stock UI binary present and executable, as it ships on the device.
    cat > "$MOCK_ROOT/usr/bin/gui" <<'EOF'
#!/bin/sh
echo "stock gui"
EOF
    chmod +x "$MOCK_ROOT/usr/bin/gui"

    AUTOSTART="$WORKTREE_ROOT/scripts/snapmaker-u1-setup-autostart.sh"

    # The package ships the platform hook, whose SSH rule the pre-flight runs.
    mkdir -p "$DEPLOY_DIR/assets/config/platform"
    cp "$WORKTREE_ROOT/assets/config/platform/hooks-snapmaker-u1.sh" \
        "$DEPLOY_DIR/assets/config/platform/"
    export HELIX_DROPBEAR_INIT="$MOCK_ROOT/etc/init.d/S50dropbear"
    export HELIX_GUI_CONFIG="$MOCK_ROOT/home/lava/printer_data/config/gui_config.json"
    mkdir -p "$(dirname "$HELIX_GUI_CONFIG")" "$BATS_TEST_TMPDIR/bin"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
    mock_pidof_dropbear ""
}

# Stub pidof: prints PIDS for `pidof dropbear` (empty = not running).
mock_pidof_dropbear() {
    cat > "$BATS_TEST_TMPDIR/bin/pidof" <<STUB
#!/bin/sh
if [ "\$1" = dropbear ] && [ -n "$1" ]; then
    echo "$1"
    exit 0
fi
exit 1
STUB
    chmod +x "$BATS_TEST_TMPDIR/bin/pidof"
}

# Stock S50dropbear: the retail gate only `start --force` bypasses.
seed_stock_dropbear() {
    cat > "$HELIX_DROPBEAR_INIT" <<'STUB'
#!/bin/sh
if [ "$2" != "--force" ] ; then
	[ x"$(custom_misc vertype 2>/dev/null)" = x"dbg" ] || exit 0
fi
STUB
    chmod +x "$HELIX_DROPBEAR_INIT"
}

seed_gui_config() {
    printf '{\n\t"system":\t{\n\t\t"open_root":\t%s\n\t}\n}\n' "$1" > "$HELIX_GUI_CONFIG"
}

# Stock firmware as a user who followed the guide leaves it: Root access on,
# SSH up.
seed_stock_ssh_ready() {
    seed_stock_dropbear
    seed_gui_config 1
    mock_pidof_dropbear 812
}

# Nothing the installer changes was touched: the refusal came first.
assert_untouched() {
    [ -x "$MOCK_ROOT/usr/bin/gui" ] || fail "gui was disabled"
    [ ! -e "$MOCK_ROOT/oem/.debug" ] || fail "/oem/.debug was created"
    [ ! -e "$MOCK_ROOT/etc/init.d/S99screen" ] || fail "S99screen was written"
}

# Pre-create a stock S99screen (no HelixScreen marker, launches /usr/bin/gui),
# matching firmware 1.3.
seed_stock_s99screen() {
    cat > "$MOCK_ROOT/etc/init.d/S99screen" <<'EOF'
#!/bin/sh
# Start/stop GUI process
start-stop-daemon -S -b -x /usr/bin/gui -m -p /var/run/gui.pid
EOF
    chmod +x "$MOCK_ROOT/etc/init.d/S99screen"
}

seed_stock_s99fbhttp() {
    cat > "$MOCK_ROOT/etc/init.d/S99fb-http" <<'EOF'
#!/bin/sh
# Stock fb-http remote-screen launcher
NAME="fb-http"
DAEMON="/usr/local/bin/fb-http.py"
start-stop-daemon -S -b -x "$DAEMON" -m -p /var/run/$NAME.pid
EOF
    chmod +x "$MOCK_ROOT/etc/init.d/S99fb-http"
}

seed_stock_s99ied() {
    cat > "$MOCK_ROOT/etc/init.d/S99input-event-daemon" <<'EOF'
#!/bin/sh
[ -f /usr/bin/input-event-daemon ] || exit 0
case "$1" in
  start) input-event-daemon ;;
  stop)  killall input-event-daemon ;;
esac
EOF
    chmod +x "$MOCK_ROOT/etc/init.d/S99input-event-daemon"
}

run_autostart() {
    HELIX_SETUP_ROOT="$MOCK_ROOT" bash "$AUTOSTART" "$DEPLOY_DIR"
}

@test "autostart parks each stock launcher as .stock, patches it, and disables gui" {
    local d="$MOCK_ROOT/etc/init.d" name seed launcher stockline says
    # The launchers skip a non-executable init, so the script must repair it.
    chmod a-x "$DEPLOY_DIR/config/helixscreen.init"
    while IFS='|' read -r name seed launcher stockline says; do
        rm -f "$d"/* "$MOCK_ROOT/oem/.debug"
        chmod +x "$MOCK_ROOT/usr/bin/gui"
        [ -z "$seed" ] || "$seed"
        run run_autostart
        [ "$status" -eq 0 ] || { echo "row: $name: $output"; return 1; }
        [ -f "$MOCK_ROOT/oem/.debug" ] && [ -f "$MOCK_ROOT/usr/bin/gui" ] && [ ! -x "$MOCK_ROOT/usr/bin/gui" ] ||
            { echo "row: $name: gui left on"; return 1; }
        grep -q HelixScreen "$d/$launcher" && [ -x "$d/$launcher" ] || { echo "row: $name: $launcher not hooked"; return 1; }
        if [ -n "$stockline" ]; then
            grep -q -- "$stockline" "$d/$launcher.stock" && ! grep -q HelixScreen "$d/$launcher.stock" ||
                { echo "row: $name: stock script not preserved"; return 1; }
            if [ "$launcher" != S99screen ]; then
                grep -q "helixscreen.init" "$d/$launcher" && grep -q "$launcher.stock" "$d/$launcher" ||
                    { echo "row: $name: delegate incomplete"; return 1; }
            fi
        fi
        # A launcher the firmware does not ship is never fabricated.
        [ "$seed" = seed_stock_s99fbhttp ] || [ ! -e "$d/S99fb-http" ] || { echo "row: $name: made S99fb-http"; return 1; }
        [ "$seed" = seed_stock_s99ied ] || [ ! -e "$d/S99input-event-daemon" ] || { echo "row: $name: made S99ied"; return 1; }
        [ -z "$says" ] || [[ "$output" == *"$says"* ]] || { echo "row: $name: no '$says' in $output"; return 1; }
        [ -x "$DEPLOY_DIR/config/helixscreen.init" ] || { echo "row: $name: init left non-executable"; return 1; }
    done <<'ROWS'
no launcher||S99screen||No S99input-event-daemon present
1.3|seed_stock_s99screen|S99screen|start-stop-daemon|1.2/1.3
1.4|seed_stock_s99fbhttp|S99fb-http|fb-http.py|
stock|seed_stock_s99ied|S99input-event-daemon|input-event-daemon|
ROWS
}

@test "autostart run twice says already patched and leaves the tree as the first run did" {
    local d="$MOCK_ROOT/etc/init.d" seed first
    for seed in : seed_stock_s99fbhttp seed_stock_s99ied; do
        echo "row: $seed"
        rm -f "$d"/*
        chmod +x "$MOCK_ROOT/usr/bin/gui"
        "$seed"
        run run_autostart
        [ "$status" -eq 0 ]
        first=$(cd "$d" && grep -r . . | sort)
        run run_autostart
        [ "$status" -eq 0 ] && [[ "$output" == *"already patched"* ]] || { echo "row: $seed: $output"; return 1; }
        [ "$(cd "$d" && grep -r . . | sort)" = "$first" ] || { echo "row: $seed: tree changed"; return 1; }
        [ ! -x "$MOCK_ROOT/usr/bin/gui" ]
        [ -f "$MOCK_ROOT/oem/.debug" ]
    done
}

@test "autostart: gui already disabled is reported, skips the pre-flight and stays off" {
    seed_stock_dropbear
    seed_gui_config 0
    chmod a-x "$MOCK_ROOT/usr/bin/gui"
    run run_autostart
    [ "$status" -eq 0 ]
    contains "already disabled" "$output"
    [ ! -x "$MOCK_ROOT/usr/bin/gui" ]
}

@test "autostart stock: with Root access on and SSH up it disables gui and names the setting" {
    seed_stock_ssh_ready
    run run_autostart
    [ "$status" -eq 0 ]
    contains "Root Access" "$output"
    [ ! -x "$MOCK_ROOT/usr/bin/gui" ]
}

@test "autostart stock pre-flight refuses without changing anything" {
    local name root_access dropbear hook says
    while IFS='|' read -r name root_access dropbear hook says; do
        echo "row: $name"
        rm -f "$HELIX_GUI_CONFIG"
        rm -rf "$DEPLOY_DIR/assets" "$DEPLOY_DIR/platform"
        mkdir -p "$DEPLOY_DIR/assets/config/platform" "$DEPLOY_DIR/platform"
        local src="$WORKTREE_ROOT/assets/config/platform/hooks-snapmaker-u1.sh"
        [ "$hook" != assets ] || cp "$src" "$DEPLOY_DIR/assets/config/platform/"
        [ "$hook" != deployed ] || cp "$src" "$DEPLOY_DIR/platform/hooks.sh"
        seed_stock_dropbear
        [ -z "$root_access" ] || seed_gui_config "$root_access"
        mock_pidof_dropbear "$dropbear"
        run run_autostart
        [ "$status" -eq 3 ] || { echo "row: $name: status $status: $output"; return 1; }
        [ -z "$says" ] || contains "${says/CONFIG/$HELIX_GUI_CONFIG}" "$output"
        assert_untouched
    done <<'ROWS'
Root access off|0|812|assets|Root access is off
Root access off, how to fix|0|812|assets|turn on Root access
no gui_config.json||812|assets|CONFIG
dropbear down|1||assets|SSH (dropbear) is not running
hook missing from the package|1|812||
deployed hooks.sh serves|0||deployed|
ROWS
}

extract_u1_restore() {
    cat > "$BATS_TEST_TMPDIR/u1_restore.sh" <<'SH_EOF'
#!/bin/sh
SH_EOF
    awk '
        /^    # Snapmaker U1: re-enable the stock UI/ { capture=1 }
        capture { print }
        capture && /^    fi$/ && ++blocks==1 { exit }
    ' "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh" >> "$BATS_TEST_TMPDIR/u1_restore.sh"

    u1_restore() {
        local platform="snapmaker-u1"
        local restored_ui=""
        # shellcheck disable=SC1091
        . "$WORKTREE_ROOT/scripts/lib/installer/u1_stock_ui.sh"
        HELIX_U1_ROOT="$MOCK_ROOT"
        # shellcheck disable=SC1091
        . "$BATS_TEST_TMPDIR/u1_restore.sh"
        printf '%s' "$restored_ui"
    }
}

@test "install then uninstall on U1 leaves init.d and gui as they were" {
    local d="$MOCK_ROOT/etc/init.d" seed before
    extract_u1_restore
    for seed in : seed_stock_s99screen seed_stock_s99fbhttp seed_stock_s99ied; do
        rm -f "$d"/*
        chmod +x "$MOCK_ROOT/usr/bin/gui"
        "$seed"
        before=$(cd "$d" && grep -r . . | sort || true)
        run run_autostart
        [ "$status" -eq 0 ] || { echo "row: $seed: install: $output"; return 1; }
        run u1_restore
        [ "$status" -eq 0 ] && [[ "$output" == *"Snapmaker stock UI"* ]] || { echo "row: $seed: $output"; return 1; }
        [ -x "$MOCK_ROOT/usr/bin/gui" ] || { echo "row: $seed: gui still off"; return 1; }
        [ "$(cd "$d" && grep -r . . | sort || true)" = "$before" ] || { echo "row: $seed: init.d is $(ls "$d")"; return 1; }
    done
}

@test "uninstall u1 removes the /oem/.debug flag we created and keeps another mod's" {
    local owner
    extract_u1_restore
    for owner in ours theirs; do
        rm -f "$MOCK_ROOT/oem/.debug" "$MOCK_ROOT/oem/.debug.helixscreen"
        chmod +x "$MOCK_ROOT/usr/bin/gui"
        [ "$owner" = ours ] || touch "$MOCK_ROOT/oem/.debug"
        run run_autostart
        [ "$status" -eq 0 ] && [ -f "$MOCK_ROOT/oem/.debug" ] || { echo "row: $owner: $output"; return 1; }
        run u1_restore
        [ "$status" -eq 0 ] && [ -d "$MOCK_ROOT/oem" ] && [ ! -e "$MOCK_ROOT/oem/.debug.helixscreen" ] ||
            { echo "row: $owner: $output"; return 1; }
        [ "$([ -e "$MOCK_ROOT/oem/.debug" ] && echo theirs || echo ours)" = "$owner" ] || { echo "row: $owner: wrong flag state"; return 1; }
    done
}
