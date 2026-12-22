#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The x86 desktop flavour (scripts/lib/installer/desktop.sh): how a run on an
# x86 box settles desktop vs kiosk, what a desktop install writes, and what its
# uninstall is allowed to remove. Every path the code reads (HOME, the systemd
# unit dir, init.d, /home, /proc, the known install roots) points into the
# test's own tmp dir.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LIB="$WORKTREE_ROOT/scripts/lib/installer"

setup() {
    load helpers
    # Command stubs that log every call, so a test can prove the desktop path
    # never reached for privileges, packages or the init system.
    STUBBIN="$BATS_TEST_TMPDIR/stubbin"
    mkdir -p "$STUBBIN"
    for c in sudo apt-get apt apt-cache dpkg-query pkexec udevadm pidof curl wget; do
        printf '#!/bin/sh\necho "%s $*" >> "%s/calls.log"\nexit 1\n' "$c" "$BATS_TEST_TMPDIR" > "$STUBBIN/$c"
        chmod +x "$STUBBIN/$c"
    done
    PATH="$STUBBIN:$PATH"
    # systemctl answers nothing active or enabled unless a test says so.
    set_systemctl ''
    # An ordinary user unless a test says root, whoever runs the suite.
    set_uid 1000

    export HOME="$BATS_TEST_TMPDIR/home/alice"
    mkdir -p "$HOME"
    unset XDG_DATA_HOME XDG_STATE_HOME KLIPPER_HOME DISPLAY WAYLAND_DISPLAY XDG_SESSION_TYPE INSTALL_DIR TMP_DIR
    export HELIX_SYSTEMD_UNIT_DIR="$BATS_TEST_TMPDIR/etc/systemd/system"
    export HELIX_INIT_D_DIR="$BATS_TEST_TMPDIR/etc/init.d"
    export HELIX_HOME_ROOT="$BATS_TEST_TMPDIR/home"
    export HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/no-proc"
    export _HELIX_KNOWN_INSTALL_DIRS="$BATS_TEST_TMPDIR/opt/helixscreen"
    export HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/no-tty"
    export HELIX_INSTALL_TTY=0
    export SUDO=""
    mkdir -p "$HELIX_SYSTEMD_UNIT_DIR" "$HELIX_INIT_D_DIR"

    local bats_traps
    bats_traps="$(trap -p EXIT INT TERM HUP)"
    for m in common logo host_profile platform permissions requirements competing_uis desktop release service helix_print_conf moonraker kiauh printer_seed plan uninstall main; do
        . "$LIB/$m.sh"
    done
    trap - ERR EXIT INT TERM HUP
    eval "$bats_traps"

    platform=x86
    X86_FLAVOUR_FLAG=""
    update_mode=false
    uninstall_mode=false
    DRY_RUN=false
    ASSUME_YES=false
    DESK="$HOME/.local/share/helixscreen"
}

# systemctl's answer to everything: is-enabled prints $1's line when asked
# about a unit named in it ("gdm3=enabled"), else nothing and exit 1.
set_systemctl() {
    mock_command_script systemctl "
echo \"systemctl \$*\" >> '$BATS_TEST_TMPDIR/calls.log'
case \"\$1\" in
    is-enabled) case '$1' in \"\$2=\"*) echo '${1#*=}'; exit 0 ;; esac; exit 1 ;;
    *) exit 1 ;;
esac"
}

# `id -u` answers UID; every other form of id runs the real one.
set_uid() {
    mock_command_script id "[ \"\$1\" = -u ] && [ \$# -eq 1 ] && { echo $1; exit 0; }
exec /usr/bin/id \"\$@\""
}

# A desktop payload: binary plus the release_info.json the release bakes.
make_payload() { # dir asset
    mkdir -p "$1/bin" "$1/assets/images" "$1/ui_xml" "$1/config"
    create_fake_elf "$1/bin/helix-screen" 02 3e
    chmod +x "$1/bin/helix-screen"
    : > "$1/assets/images/helix-icon-256.png"
    printf '{"project_name":"helixscreen","project_owner":"prestonbrown","version":"v1.2.3","asset_name":"%s"}\n' \
        "$2" > "$1/release_info.json"
}

make_desktop_install() { make_payload "$DESK" helixscreen-x86-desktop.zip; }

# An x86 install that predates the desktop flavour: no release_info.json.
make_kiosk_install() { # dir
    mkdir -p "$1/bin"
    printf '#!/bin/sh\n' > "$1/bin/helix-screen"
    chmod +x "$1/bin/helix-screen"
}

called() { grep -qs "^$1" "$BATS_TEST_TMPDIR/calls.log"; }

# Flags

@test "--desktop and --kiosk set the flavor flag, and together are refused" {
    local args want
    while IFS='|' read -r args want; do
        X86_FLAVOUR_FLAG=""
        if [ "$want" = refused ]; then
            run parse_installer_args $args
            [ "$status" -eq 1 ] && [[ "$output" == *"cannot be combined"* ]] || { echo "row: $args: $output"; return 1; }
        else
            parse_installer_args $args
            [ "$X86_FLAVOUR_FLAG" = "$want" ] || { echo "row: $args: $X86_FLAVOUR_FLAG"; return 1; }
        fi
    done <<'ROWS'
--desktop|desktop
--kiosk|kiosk
|
--desktop --kiosk|refused
--kiosk --desktop|refused
ROWS
}

@test "--desktop and --kiosk are refused off x86, naming the platform" {
    local flag
    for flag in desktop:pi kiosk:k1; do
        platform=${flag#*:} X86_FLAVOUR_FLAG=${flag%:*}
        run resolve_x86_flavour
        [ "$status" -eq 1 ] && [[ "$output" == *"--${flag%:*} applies to x86_64 Linux only"*"$platform system"* ]] ||
            { echo "row: $flag: $output"; return 1; }
    done
}

@test "off x86 with no flag the platform and plan are untouched" {
    platform=pi
    export DISPLAY=:0
    resolve_x86_flavour
    [ "$platform" = pi ]
    [ -z "$X86_FLAVOUR_REASON" ]
    [ -z "$(x86_flavour_plan_text)" ]
}

# Precedence: flag > existing install > ask or infer

# setup names what is on the host, then the session and the run. The tty always
# answers "n", so a row that comes out x86-desktop was not asked.
@test "the x86 flavor follows the flag, then the install on disk, then the session" {
    local name setup flag want reason item
    local kiosk_home="make_kiosk_install $HOME/helixscreen"
    printf 'n\n' > "$BATS_TEST_TMPDIR/tty"
    while IFS='|' read -r name setup flag want reason; do
        echo "row: $name"
        rm -rf "$DESK" "$HELIX_HOME_ROOT"/*/helixscreen "$HELIX_SYSTEMD_UNIT_DIR"/*
        set_systemctl ''
        set_uid 1000
        unset DISPLAY
        platform=x86 X86_FLAVOUR_FLAG="$flag" update_mode=false uninstall_mode=false DRY_RUN=false ASSUME_YES=false
        HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/no-tty"
        for item in $setup; do
            case $item in
                desk) make_desktop_install ;;
                desk-kiosk-zip) make_payload "$DESK" helixscreen-x86.zip ;;
                kiosk) make_kiosk_install "$HOME/helixscreen" ;;
                other-kiosk) make_kiosk_install "$HELIX_HOME_ROOT/pi/helixscreen" ;;
                hand-desktop) make_payload "$HOME/helixscreen" helixscreen-x86-desktop.zip ;;
                service) : > "$HELIX_SYSTEMD_UNIT_DIR/helixscreen.service" ;;
                x) export DISPLAY=:0 ;;
                gdm-on) set_systemctl 'gdm3=enabled' ;;
                gdm-off) set_systemctl 'gdm3=disabled' ;;
                root) set_uid 0; ASSUME_YES=true ;;
                update) update_mode=true ;;
                uninstall) uninstall_mode=true ;;
                dry) DRY_RUN=true ;;
                tty) HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty" ;;
                self) export HELIX_SELF_UPDATE=1 ;;
            esac
        done
        resolve_x86_flavour < /dev/null >/dev/null 2>&1 || { echo "row: $name: failed"; return 1; }
        unset HELIX_SELF_UPDATE
        [ "$platform" = "$want" ] && { [ -z "$reason" ] || [ "$X86_FLAVOUR_REASON" = "$reason" ]; } ||
            { echo "row: $name: $platform, $X86_FLAVOUR_REASON"; return 1; }
        case $name in
            "dry run") [ "$(x86_flavour_plan_text)" = "window on this desktop (desktop session found; a real run asks)" ] ;;
            "bare box") [ "$(x86_flavour_plan_text)" = "kiosk, takes over the screen (no desktop session found)" ] ;;
        esac || { echo "row: $name: plan $(x86_flavour_plan_text)"; return 1; }
    done <<'ROWS'
flag over desktop install|desk|kiosk|x86|--kiosk
flag over kiosk install|kiosk|desktop|x86-desktop|--desktop
desktop install, no session|desk update||x86-desktop|existing install
kiosk install stays|kiosk x update||x86|existing install
kiosk service alone|service x||x86|existing install
another user's kiosk|other-kiosk x||x86|
desktop tarball by hand|hand-desktop x||x86-desktop|desktop session found
kiosk payload at desktop root|desk-kiosk-zip x||x86-desktop|desktop session found
in-app update|desk kiosk x self||x86|in-app update
bare box|tty||x86|no desktop session found
session, no terminal|x||x86-desktop|desktop session found
display manager over ssh|gdm-on||x86-desktop|
display manager disabled|gdm-off||x86|
root on a desktop box|root gdm-on x||x86|running as root
update never asks|x update tty||x86-desktop|
dry run|x dry tty||x86-desktop|
uninstall, no desktop install|x uninstall||x86|
ROWS
}

@test "both flavours installed and no flag is refused" {
    make_desktop_install
    make_kiosk_install "$HOME/helixscreen"
    run resolve_x86_flavour
    [ "$status" -eq 1 ]
    contains "--desktop or --kiosk" "$output"
}

@test "a fresh install in a desktop session asks: n is kiosk, Enter the window, end of input neither" {
    export DISPLAY=:0
    HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty"
    local answer want
    while IFS='|' read -r answer want; do
        echo "row: $answer"
        platform=x86
        printf "$answer" > "$HELIX_TTY_DEVICE"
        resolve_x86_flavour < /dev/null 2> "$BATS_TEST_TMPDIR/err"
        [ "$platform" = "$want" ] && [ "$X86_FLAVOUR_REASON" = "you chose" ] || { echo "row: '$answer': $platform"; return 1; }
        grep -q "Run HelixScreen in a window on this desktop?" "$BATS_TEST_TMPDIR/err"
    done <<'ROWS'
n\n|x86
\n|x86-desktop
ROWS
    platform=x86
    : > "$HELIX_TTY_DEVICE"
    run resolve_x86_flavour < /dev/null
    [ "$status" -eq 1 ]
    contains "Nothing changed" "$output"
}

@test "a desktop install run as root is found and refused; as a user it needs no sudo" {
    make_desktop_install
    set_uid 0
    resolve_x86_flavour
    [ "$platform" = x86-desktop ]
    run check_permissions x86-desktop
    [ "$status" -eq 1 ]
    contains "without sudo" "$output"
    contains "--kiosk" "$output"
    set_uid 1000
    SUDO=sudo
    check_permissions x86-desktop
    [ -z "$SUDO" ]
}

# Paths, download and validation

@test "the desktop root is under the XDG data dir, never ~/helixscreen" {
    [ "$(desktop_install_root)" = "$HOME/.local/share/helixscreen" ]
    XDG_DATA_HOME="$BATS_TEST_TMPDIR/xdg"
    [ "$(desktop_install_root)" = "$BATS_TEST_TMPDIR/xdg/helixscreen" ]
    # The spec says a relative XDG_DATA_HOME is ignored.
    XDG_DATA_HOME="relative/data"
    [ "$(desktop_install_root)" = "$HOME/.local/share/helixscreen" ]
}

@test "a home that needs quoting has no desktop root" {
    HOME="$BATS_TEST_TMPDIR/home/al ice"
    run desktop_install_root
    [ "$status" -ne 0 ]
    HOME=""
    run desktop_install_root
    [ "$status" -ne 0 ]
}

@test "set_install_paths keeps the desktop root even beside a kiosk install" {
    make_kiosk_install "$BATS_TEST_TMPDIR/opt/helixscreen"
    _USER_INSTALL_DIR=""
    set_install_paths x86-desktop
    [ "$INSTALL_DIR" = "$DESK" ]
    [ -z "$INIT_SCRIPT_DEST" ]
    [ -z "$KLIPPER_USER" ]
    [ "$(install_log_dest)" = "$HOME/.local/state/helixscreen/helixscreen-install.log" ]
}

@test "the desktop downloads the x86-desktop artifacts" {
    [ "$(get_download_platform x86-desktop)" = x86-desktop ]
    [ "$(helix_self_update_asset x86-desktop)" = helixscreen-x86-desktop.zip ]
    _ensure_manifest() { return 1; }
    local zip_filename tar_filename zip_r2 tar_r2 zip_gh tar_gh tar_http zip_sha tar_sha manifest_ok
    _release_candidates v1.2.3 "$(get_release_platform x86-desktop)"
    [ "$zip_filename" = helixscreen-x86-desktop.zip ]
    [ "$tar_filename" = helixscreen-x86-desktop-v1.2.3.tar.gz ]
    contains "/releases/download/v1.2.3/helixscreen-x86-desktop.zip" "$zip_gh"
    # The kiosk keeps its own.
    [ "$(helix_self_update_asset x86)" = helixscreen-x86.zip ]
}

@test "the desktop binary is validated as x86_64" {
    create_fake_elf "$BATS_TEST_TMPDIR/x64" 02 3e
    create_fake_aarch64_elf "$BATS_TEST_TMPDIR/a64"
    run validate_binary_architecture "$BATS_TEST_TMPDIR/x64" x86-desktop
    [ "$status" -eq 0 ]
    contains "x86_64 64-bit" "$output"
    run validate_binary_architecture "$BATS_TEST_TMPDIR/a64" x86-desktop
    [ "$status" -eq 1 ]
    contains "Architecture mismatch" "$output"
}

@test "the desktop finds nothing to disable, register or apt-install" {
    mkdir -p "$HOME/kiauh/kiauh/extensions"
    platform=x86
    detect_kiauh
    [ -n "$KIAUH_DIR" ]
    platform=x86-desktop
    detect_kiauh
    [ -z "$KIAUH_DIR" ]
    printf '[server]\nhost: 0.0.0.0\n' > "$BATS_TEST_TMPDIR/moonraker.conf"
    MOONRAKER_CONF_PATHS="$BATS_TEST_TMPDIR/moonraker.conf"
    detect_moonraker_integration x86
    contains update-manager "$MOONRAKER_ADDS"
    detect_moonraker_integration x86-desktop
    [ -z "$MOONRAKER_ADDS" ]
    INIT_SYSTEM=systemd
    set_systemctl 'KlipperScreen=enabled'
    platform=x86
    detect_competing_uis
    [ "$COMPETING_UIS_FOUND" = KlipperScreen ]
    platform=x86-desktop
    detect_competing_uis
    [ -z "$COMPETING_UIS_FOUND" ]
    PATH="$STUBBIN" detect_missing_unzip
    [ -z "$MISSING_UNZIP_PKG" ]
    [ "$(plan_adds_line)" = "app menu entry" ]
}

# The whole install, from a --local archive

# Run main() as an x86 box whose init system is whatever the test host has.
run_main() {
    detect_platform() { echo x86; }
    detect_init_system() { INIT_SYSTEM=systemd; }
    run main "$@"
}

make_archive() { # asset name
    local pkg="$BATS_TEST_TMPDIR/pkg-$1/helixscreen"
    make_payload "$pkg" "$1"
    head -c 1100000 /dev/urandom > "$pkg/assets/pad.bin"
    tar -czf "$BATS_TEST_TMPDIR/$2" -C "$BATS_TEST_TMPDIR/pkg-$1" helixscreen
}

@test "a desktop install writes the payload and the menu entry, and nothing system-wide" {
    make_archive helixscreen-x86-desktop.zip helixscreen-x86-desktop-v1.2.3.tar.gz
    run_main --desktop --local "$BATS_TEST_TMPDIR/helixscreen-x86-desktop-v1.2.3.tar.gz"
    [ "$status" -eq 0 ] || fail "main failed ($status): $output"

    [ -x "$DESK/bin/helix-screen" ]
    desktop_root_is_ours "$DESK"
    entry="$HOME/.local/share/applications/helixscreen.desktop"
    grep -qx "Exec=$DESK/bin/helix-screen" "$entry"
    grep -qx "Icon=$DESK/assets/images/helix-icon-256.png" "$entry"
    grep -qx "Terminal=false" "$entry"
    grep -qx "Categories=Utility;" "$entry"
    [ ! -e "$HOME/.config/autostart/helixscreen.desktop" ]
    [ -f "$HOME/.local/state/helixscreen/helixscreen-install.log" ]

    [ -z "$(ls -A "$HELIX_SYSTEMD_UNIT_DIR")" ]
    [ -z "$(ls -A "$HELIX_INIT_D_DIR")" ]
    for c in sudo apt-get systemctl udevadm pkexec; do
        if called "$c"; then fail "the desktop install ran $c: $(cat "$BATS_TEST_TMPDIR/calls.log")"; fi
    done
    contains "window on this desktop (--desktop)" "$output"
    # Every step the plan counted closes, and no more.
    contains "[4/4] Added HelixScreen to the app menu" "$output"
    lacks "/4] Set up service" "$output"
    contains "--moonraker ws://PRINTER_IP:7125" "$output"
    contains "re-running this installer" "$output"
}

@test "a desktop install refuses a foreign directory at its root, before changing anything" {
    mkdir -p "$DESK/notes"
    echo keep > "$DESK/notes/mine.txt"
    make_archive helixscreen-x86-desktop.zip helixscreen-x86-desktop-v1.2.3.tar.gz
    run_main --desktop --local "$BATS_TEST_TMPDIR/helixscreen-x86-desktop-v1.2.3.tar.gz"
    [ "$status" -eq 1 ]
    contains "is not a HelixScreen desktop install" "$output"
    [ "$(cat "$DESK/notes/mine.txt")" = keep ]
    [ ! -e "$DESK.old" ]
    [ ! -e "$HOME/.local/share/applications/helixscreen.desktop" ]
}

@test "an --update with no flag finds the desktop install and keeps its settings" {
    make_archive helixscreen-x86-desktop.zip helixscreen-x86-desktop-v1.2.3.tar.gz
    run_main --desktop --local "$BATS_TEST_TMPDIR/helixscreen-x86-desktop-v1.2.3.tar.gz"
    [ "$status" -eq 0 ] || fail "install failed ($status): $output"
    printf '{"config_version":3,"printer":{"moonraker_host":"10.0.0.9"}}\n' > "$DESK/config/settings.json"
    echo v2 > "$BATS_TEST_TMPDIR/pkg-helixscreen-x86-desktop.zip/helixscreen/ui_xml/marker.txt"
    tar -czf "$BATS_TEST_TMPDIR/helixscreen-x86-desktop-v1.2.4.tar.gz" \
        -C "$BATS_TEST_TMPDIR/pkg-helixscreen-x86-desktop.zip" helixscreen
    export DISPLAY=:0

    run_main --update --local "$BATS_TEST_TMPDIR/helixscreen-x86-desktop-v1.2.4.tar.gz"
    [ "$status" -eq 0 ] || fail "update failed ($status): $output"
    contains "window on this desktop (existing install)" "$output"
    [ "$(cat "$DESK/ui_xml/marker.txt")" = v2 ]
    grep -q 10.0.0.9 "$DESK/config/settings.json"
    [ ! -e "$DESK.old" ]
}

@test "--dry-run states the desktop flavour and changes nothing" {
    make_archive helixscreen-x86-desktop.zip helixscreen-x86-desktop-v1.2.3.tar.gz
    export DISPLAY=:0
    run_main --dry-run --local "$BATS_TEST_TMPDIR/helixscreen-x86-desktop-v1.2.3.tar.gz"
    [ "$status" -eq 0 ] || fail "dry run failed ($status): $output"
    contains "Mode       window on this desktop (desktop session found)" "$output"
    contains "app menu entry" "$output"
    [ ! -e "$DESK" ]
    [ ! -e "$HOME/.local/share/applications" ]
}

@test "a kiosk archive handed to a desktop install is refused before it lands" {
    make_desktop_install
    echo keep > "$DESK/config/settings.json"
    make_archive helixscreen-x86.zip helixscreen-x86-v1.2.4.tar.gz
    run_main --desktop --local "$BATS_TEST_TMPDIR/helixscreen-x86-v1.2.4.tar.gz"
    [ "$status" -ne 0 ]
    contains "not the x86 desktop build" "$output"
    [ "$(cat "$DESK/config/settings.json")" = keep ]
    desktop_root_is_ours "$DESK"
}

# Uninstall

@test "--uninstall finds the desktop install with no flags and removes only it" {
    make_desktop_install
    make_kiosk_install "$BATS_TEST_TMPDIR/opt/helixscreen"
    rm -rf "$BATS_TEST_TMPDIR/opt"
    INSTALL_DIR="$DESK"
    write_desktop_entry
    mkdir -p "$HOME/.local/state/helixscreen"
    echo log > "$HOME/.local/state/helixscreen/helixscreen-install.log"
    echo mine > "$HOME/notes.txt"

    run_main --uninstall
    [ "$status" -eq 0 ] || fail "uninstall failed ($status): $output"
    [ ! -e "$DESK" ]
    [ ! -e "$HOME/.local/share/applications/helixscreen.desktop" ]
    [ ! -e "$HOME/.local/state/helixscreen" ]
    [ "$(cat "$HOME/notes.txt")" = mine ]
    for c in sudo systemctl; do
        if called "$c"; then fail "the desktop uninstall ran $c"; fi
    done
}

@test "the desktop uninstall refuses a root that is not provably ours" {
    local root="$DESK" kind
    for kind in "kiosk payload" "no release_info" symlink; do
        echo "row: $kind"
        rm -rf "$DESK"
        case $kind in
            "kiosk payload") make_payload "$DESK" helixscreen-x86.zip ;;
            "no release_info") make_payload "$DESK" helixscreen-x86-desktop.zip; rm "$DESK/release_info.json" ;;
            symlink)
                make_payload "$BATS_TEST_TMPDIR/elsewhere/helixscreen" helixscreen-x86-desktop.zip
                mkdir -p "$HOME/.local/share"
                ln -s "$BATS_TEST_TMPDIR/elsewhere/helixscreen" "$DESK" ;;
        esac
        INSTALL_DIR="$DESK"
        if [ "$kind" = symlink ]; then run remove_desktop_root "$DESK"; else run uninstall_desktop; fi
        [ "$status" -eq 1 ] && [ -x "$DESK/bin/helix-screen" ] || { echo "row: $kind: $output"; return 1; }
        [ "$kind" != "kiosk payload" ] || contains "Refusing to remove" "$output"
    done
}

@test "the desktop uninstall leaves a menu entry it did not write" {
    make_desktop_install
    mkdir -p "$HOME/.local/share/applications"
    printf '[Desktop Entry]\nExec=/usr/bin/helix-screen\n' > "$HOME/.local/share/applications/helixscreen.desktop"
    INSTALL_DIR="$DESK"
    run uninstall_desktop
    [ "$status" -eq 0 ]
    [ ! -e "$DESK" ]
    [ -f "$HOME/.local/share/applications/helixscreen.desktop" ]
}

@test "the standalone uninstaller removes only the desktop install, asking which when both exist" {
    mock_command_script uname 'case "$1" in -m) echo x86_64 ;; *) echo 6.1.0 ;; esac'
    make_desktop_install
    INSTALL_DIR="$DESK"
    write_desktop_entry
    unset INSTALL_DIR
    run sh "$UNINSTALL_BUNDLE" --force
    [ "$status" -eq 0 ] || fail "standalone uninstall failed ($status): $output"
    [ ! -e "$DESK" ]
    [ ! -e "$HOME/.local/share/applications/helixscreen.desktop" ]
    if called systemctl; then fail "the standalone desktop uninstall ran systemctl"; fi
    make_desktop_install
    make_kiosk_install "$HOME/helixscreen"
    run sh "$UNINSTALL_BUNDLE" --force
    [ "$status" -eq 1 ]
    contains "--desktop or --kiosk" "$output"
    run sh "$UNINSTALL_BUNDLE" --force --desktop
    [ "$status" -eq 0 ] || fail "standalone --desktop uninstall failed ($status): $output"
    [ ! -e "$DESK" ]
    [ -x "$HOME/helixscreen/bin/helix-screen" ]
}
