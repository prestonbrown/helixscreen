#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The installer's read-only pass: the plan it builds, how it asks, and the
# --dry-run and --verbose flags.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LIB="$WORKTREE_ROOT/scripts/lib/installer"

# Inert stand-ins for every command that could reach the host's package
# manager, init system or privilege prompt. Each exits 1 and logs its call;
# a test that needs other behaviour overwrites its stub.
stub() { # name body
    printf '#!/bin/sh\necho "%s $*" >> "%s/calls.log"\n%s\n' \
        "$1" "$BATS_TEST_TMPDIR" "${2:-exit 1}" > "$STUBBIN/$1"
    chmod +x "$STUBBIN/$1"
}

setup() {
    STUBBIN="$BATS_TEST_TMPDIR/stubbin"
    mkdir -p "$STUBBIN"
    for c in systemctl sudo apt-get apt apt-cache dpkg-query pkexec udevadm pidof config-manager curl wget; do
        stub "$c"
    done
    PATH="$STUBBIN:$PATH"

    load helpers
    skip_line_tracking
    # From here helpers.bash owns systemctl: its inert shim, scripted with
    # mock_command_script. The rest of the stubs go back in front of
    # everything, the test sandbox included.
    rm "$STUBBIN/systemctl"
    PATH="$STUBBIN:$PATH"
    export HELIX_INSTALL_TTY=0
    export SUDO=""
    # main.sh installs its own EXIT/signal/ERR traps at source time; put
    # bats' back so a failing test still reports.
    local bats_traps
    bats_traps="$(trap -p EXIT INT TERM HUP)"
    for m in common logo host_profile platform permissions requirements competing_uis desktop release service helix_print_conf moonraker kiauh plan uninstall main; do
        . "$LIB/$m.sh"
    done
    trap - ERR EXIT INT TERM HUP
    eval "$bats_traps"
}

@test "tty_confirm: --yes, no terminal, and what the tty device answers (never stdin)" {
    local yes tty default want
    while read -r yes tty default want; do
        HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty"
        case "$tty" in
            none) HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/no-tty" ;;
            eof) : > "$HELIX_TTY_DEVICE" ;;
            *) printf '%b' "$tty" > "$HELIX_TTY_DEVICE" ;;
        esac
        ASSUME_YES="$yes"
        run tty_confirm "Continue?" "$default" <<< "y"
        [ "$status" -eq "$want" ] || fail "yes=$yes tty=$tty default=$default: $status, want $want"
    done <<'EOF'
true none n 0
false none y 0
false none n 1
false n\n y 1
false eof y 1
false \n y 0
EOF
}

@test "library detection: installs nothing, is quiet, Pi only, and only tells without privileges" {
    stub apt-get 'echo "apt-get $*" >> "'"$BATS_TEST_TMPDIR"'/apt.log"'
    detect_missing_runtime_deps ad5m
    [ -z "$MISSING_RUNTIME_DEPS" ]
    HELIX_INSTALL_VERBOSE=0 run detect_missing_runtime_deps pi
    lacks "WARN" "$output"
    detect_missing_runtime_deps pi
    [ -n "$MISSING_RUNTIME_DEPS" ]
    [ ! -f "$BATS_TEST_TMPDIR/apt.log" ]
    _has_no_new_privs() { return 0; }
    run detect_missing_runtime_deps pi
    contains "sudo apt-get install libdrm2" "$output"
    detect_missing_runtime_deps pi 2>/dev/null
    [ -z "$MISSING_RUNTIME_DEPS" ]
    MISSING_UNZIP_PKG="" COMPETING_UIS_FOUND=""
    plan_count_steps
    [ "$STEP_TOTAL" -eq 6 ]
}

@test "unzip is named when apt can install it, and only the install step installs it" {
    _has_no_new_privs() { return 1; }
    # Only the stubs on PATH: no unzip, and an apt-get that logs any call.
    PATH="$STUBBIN" detect_missing_unzip
    [ "$MISSING_UNZIP_PKG" = unzip ]
    if grep -qs 'apt-get' "$BATS_TEST_TMPDIR/calls.log"; then fail "detection ran apt-get"; fi
    rm "$STUBBIN/apt-get"
    PATH="$STUBBIN" detect_missing_unzip
    [ -z "$MISSING_UNZIP_PKG" ]
    MISSING_UNZIP_PKG=unzip
    stub apt-get 'exit 0'
    run install_missing_unzip
    grep -q 'apt-get install -y --no-install-recommends unzip' "$BATS_TEST_TMPDIR/calls.log" \
        || fail "apt-get install was not run"
}

@test "competing UIs are listed per platform, and detection stops nothing" {
    mock_command_script systemctl 'echo "systemctl $*" >> "'"$BATS_TEST_TMPDIR"'/calls.log"
case "$*" in *is-active*KlipperScreen*) exit 0 ;; esac
exit 1'
    INIT_SYSTEM=systemd
    detect_competing_uis
    contains KlipperScreen "$COMPETING_UIS_FOUND"
    INIT_SYSTEM=sysv K1_FIRMWARE=stock_klipper
    stub pidof 'case "$1" in Monitor) echo 123 ;; *) exit 1 ;; esac'
    detect_competing_uis
    [ "$COMPETING_UIS_FOUND" = Creality-UI ]
    K1_FIRMWARE=simple_af
    detect_competing_uis
    [ -z "$COMPETING_UIS_FOUND" ]
    AD5M_FIRMWARE=klipper_mod
    stub ps 'echo "root 321 1 0 00:00 ? 00:00:01 python3 /root/KlipperScreen/screen.py"; exit 0'
    detect_competing_uis
    [ "$COMPETING_UIS_FOUND" = KlipperScreen ]
    if grep -qsE 'systemctl (stop|disable|mask|daemon-reload)|kill' "$BATS_TEST_TMPDIR/calls.log"; then
        fail "detection changed something"
    fi
}

@test "Moonraker detection: plans what is absent, nothing that is there or included, writes nothing" {
    KLIPPER_CONFIG_DIR="$BATS_TEST_TMPDIR/printer_data/config"
    local conf="$KLIPPER_CONFIG_DIR/moonraker.conf" asvc="$BATS_TEST_TMPDIR/printer_data/moonraker.asvc"
    mkdir -p "$KLIPPER_CONFIG_DIR"
    printf '[server]\n' > "$conf"
    : > "$asvc"
    detect_moonraker_integration pi
    contains update-manager "$MOONRAKER_ADDS"
    contains allowlist "$MOONRAKER_ADDS"
    [ "$(cat "$conf")" = "[server]" ]
    [ ! -s "$asvc" ]

    printf 'helixscreen\n' > "$asvc"
    printf '[update_manager helixscreen]\n' > "$conf"
    detect_moonraker_integration pi
    [ -z "$MOONRAKER_ADDS" ]

    printf '[server]\n[include mainsail.conf]\n' > "$conf"
    printf '[update_manager helixscreen]\n' > "$KLIPPER_CONFIG_DIR/mainsail.conf"
    detect_moonraker_integration pi
    [ -z "$MOONRAKER_ADDS" ]
}

@test "KIAUH is found unless registration is skipped or the extension is there" {
    HOME="$BATS_TEST_TMPDIR/home"
    mkdir -p "$HOME/kiauh/kiauh/extensions"
    skip_kiauh_registration=false
    detect_kiauh
    [ "$KIAUH_DIR" = "$HOME/kiauh/kiauh/extensions" ]
    skip_kiauh_registration=true
    detect_kiauh
    [ -z "$KIAUH_DIR" ]
    skip_kiauh_registration=false
    mkdir "$HOME/kiauh/kiauh/extensions/helixscreen"
    detect_kiauh
    [ -z "$KIAUH_DIR" ]
    [ -z "$(plan_adds_line)" ]
}

@test "adopting a legacy payload needs a terminal yes; --yes alone declines" {
    printf 'y\n' > "$BATS_TEST_TMPDIR/tty"
    HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty"
    ASSUME_YES=false
    run payload_legacy_prompt_adopt /opt/helixscreen < /dev/null
    [ "$status" -eq 0 ]
    HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/no-tty"
    ASSUME_YES=true
    run payload_legacy_prompt_adopt /opt/helixscreen < /dev/null
    [ "$status" -eq 1 ]
    payload_legacy_prompt_adopt /opt/helixscreen < /dev/null || true
    [ "$ASSUME_YES" = true ]
}

@test "detect_tmp_dir probes writability without sudo" {
    SUDO=sudo
    stub sudo 'exit 0'
    mkdir -p "$BATS_TEST_TMPDIR/ro" "$BATS_TEST_TMPDIR/home"
    chmod a-w "$BATS_TEST_TMPDIR/ro"
    INSTALL_DIR="$BATS_TEST_TMPDIR/ro/helixscreen"
    HOME="$BATS_TEST_TMPDIR/home"
    TMP_DIR=""
    detect_tmp_dir
    chmod u+w "$BATS_TEST_TMPDIR/ro"
    [ "$TMP_DIR" = "$HOME/.helixscreen-install" ]
    if grep -qs '^sudo' "$BATS_TEST_TMPDIR/calls.log"; then fail "detection ran sudo"; fi
}

@test "the AD5M gcodes root is swept by both uninstallers on ad5m only, never by install" {
    AD5M_GCODES_ROOT="$BATS_TEST_TMPDIR/data"
    mkdir -p "$AD5M_GCODES_ROOT"
    local zip="$AD5M_GCODES_ROOT/helixscreen-ad5m-v1.0.0.zip" fn file line
    : > "$zip"
    TMP_DIR="$BATS_TEST_TMPDIR/helixscreen-install"
    set_install_paths ad5m forge_x
    [ -f "$zip" ] || fail "install swept the gcodes root"
    while read -r fn file; do
        line=$(_fn_body "$fn" "$WORKTREE_ROOT/scripts/$file" | grep 'cleanup_ad5m_gcodes_root') \
            || fail "$file: $fn() does not sweep the gcodes root"
        : > "$zip"
        platform=k1; eval "$line"
        [ -f "$zip" ] || fail "$file: swept on k1"
        platform=ad5m; eval "$line"
        [ ! -e "$zip" ] || fail "$file: not swept on ad5m"
    done <<'EOF'
uninstall lib/installer/uninstall.sh
remove_installation bundle-uninstaller.sh
EOF
}

@test "check_disk_space defers a write probe sudo would have to ask for" {
    SUDO=sudo
    stub sudo 'exit 1'
    INSTALL_DIR="/nonexistent-helix-root/helixscreen"
    HELIX_DATA_MOUNT_CANDIDATES="/nonexistent-helix-data"
    DISK_CHECK_DEFERRED=""
    check_disk_space ad5x
    [ "$DISK_CHECK_DEFERRED" = 1 ]
    if grep -qs 'sudo dd' "$BATS_TEST_TMPDIR/calls.log"; then fail "probe ran sudo without -n"; fi
}

@test "probe_release: a time-limited HEAD finds the archive and downloads nothing" {
    _probe_setup
    stub curl 'case "$*" in
  --version*) echo "curl 8.0.0" ;;
  *manifest.json*) printf "{\"version\":\"1.2.3\",\"assets\":{\"pi\":{\"zip_sha256\":\"ab\"}}}" ;;
  *r2.test/releases/v1.2.3/helixscreen-pi.zip*) printf 200 ;;
  *) exit 22 ;;
esac'
    probe_release v1.2.3 pi
    [ "$PROBE_SIZE_TEXT" = "SHA256 available" ]
    [ ! -e "$TMP_DIR" ]
    grep -q 'r2.test/releases/v1.2.3/helixscreen-pi.zip' "$BATS_TEST_TMPDIR/calls.log"
    grep 'http_code' "$BATS_TEST_TMPDIR/calls.log" | grep -q -- '--max-time' \
        || fail "HEAD without --max-time"
}

@test "probe_release: all 404 stops, unreachable goes on unchecked, --local needs no network" {
    _probe_setup
    stub curl 'case "$*" in --version*) echo "curl 8.0.0" ;; *http_code*) printf 404 ;; *) exit 22 ;; esac'
    run probe_release v9.9.9 pi
    [ "$status" -eq 1 ]
    contains "No HelixScreen v9.9.9 release for pi" "$output"

    stub curl 'case "$*" in
  --version*) echo "curl 8.0.0" ;;
  *http_code*r2.test*) printf 000; exit 28 ;;
  *http_code*) printf 404 ;;
  *) exit 22 ;;
esac'
    run probe_release v1.2.3 pi
    [ "$status" -eq 0 ]
    probe_release v1.2.3 pi
    contains "release not checked" "$PROBE_SIZE_TEXT"

    : > "$BATS_TEST_TMPDIR/calls.log"
    local_tarball="$BATS_TEST_TMPDIR/helixscreen-pi-v1.2.3.tar.gz"
    head -c 1700000 /dev/zero > "$local_tarball"
    probe_release v1.2.3 pi
    [ "$PROBE_SIZE_TEXT" = "local file, $(file_size_text "$local_tarball")" ] \
        || fail "plan says '$PROBE_SIZE_TEXT', step says '$(file_size_text "$local_tarball")'"
    if grep -qs '^curl' "$BATS_TEST_TMPDIR/calls.log"; then fail "probed the network"; fi
}

_probe_setup() {
    TMP_DIR="$BATS_TEST_TMPDIR/scratch"
    R2_BASE_URL=https://r2.test HTTP_BASE_URL=http://mirror.test R2_CHANNEL=stable
    local_tarball=""
}

@test "_url_probe through wget: --spider reads 404 as missing, without it nothing is fetched" {
    _has_real_curl() { return 1; }
    cd "$BATS_TEST_TMPDIR"
    stub wget 'case "$*" in --help*) echo "usage: wget URL" ;; *) exit 0 ;; esac'
    [ "$(_url_probe http://mirror.test/x.zip)" = unknown ]
    if grep -q 'mirror.test' "$BATS_TEST_TMPDIR/calls.log"; then fail "the shim was asked to fetch"; fi
    stub wget 'case "$*" in --help*) echo "  --spider" ;; *) echo "wget: server returned error: HTTP/1.1 404 Not Found" >&2; exit 8 ;; esac'
    [ "$(_url_probe http://mirror.test/x.zip)" = missing ]
    grep -q -- '--spider' "$BATS_TEST_TMPDIR/calls.log"
    grep -q -- '-O /dev/null' "$BATS_TEST_TMPDIR/calls.log"
}

_cp_setup() {
    TMP_DIR="$BATS_TEST_TMPDIR/scratch/helixscreen-install"
    INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    update_mode=false DRY_RUN=false ASSUME_YES=false SUDO=""
    INIT_SYSTEM=systemd KLIPPER_USER=pi UI_UTF8=0
    MISSING_RUNTIME_DEPS="" MISSING_UNZIP_PKG="" COMPETING_UIS_FOUND=""
    MOONRAKER_ADDS="" KIAUH_DIR="" PROBE_SIZE_TEXT="" DISK_CHECK_DEFERRED=""
    KIAUH_SUDO="" KIAUH_WRITE_SKIPPED=""
}

@test "a dry run shows the plan, with the klipper.service enable only when the install makes it" {
    _cp_setup
    DRY_RUN=true
    mock_command_script "systemctl" '
case "$1 $2" in
    "is-active --quiet") exit 0 ;;
    "is-enabled klipper.service") echo disabled; exit 1 ;;
esac
exit 3'
    COMPETING_UIS_FOUND=KlipperScreen
    run confirm_point pi v1.2.3
    [ "$status" -eq 0 ]
    contains "Install    v1.2.3 (stable)" "$output"
    contains "Disable    KlipperScreen" "$output"
    contains "Dry run, nothing changed." "$output"
    lacks "Checked system" "$output"
    lacks "klipper.service" "$output"
    [ ! -e "$TMP_DIR" ]
    COMPETING_UIS_FOUND=makerbase-client
    run confirm_point pi v1.2.3
    contains "Disable    makerbase-client" "$output"
    contains "Enable     klipper.service" "$output"
}

@test "confirm_point with no terminal continues, closes Checked system and opens the log" {
    _cp_setup
    UI_TTY=0
    run confirm_point pi v1.2.3
    [ "$status" -eq 0 ]
    contains "Checked system ... ok (pi, systemd, user pi)" "$output"
    grep -q 'PLAN Install: v1.2.3' "$TMP_DIR/install.log"
}

@test "--update never asks and shows Update <installed> -> <target>, or Install when unreadable" {
    _cp_setup
    UI_TTY=1
    update_mode=true
    mkdir -p "$INSTALL_DIR"
    printf 'n\n' > "$BATS_TEST_TMPDIR/tty"
    HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty"
    run confirm_point pi v1.2.3
    [ "$status" -eq 0 ]
    contains "  Install    v1.2.3 (stable)" "$output"
    lacks "Update " "$output"
    printf '{"project_name":"helixscreen","version":"v1.2.2"}' > "$INSTALL_DIR/release_info.json"
    run confirm_point pi v1.2.3
    [ "$status" -eq 0 ]
    contains "  Update     v1.2.2 -> v1.2.3 (stable)" "$output"
    lacks "  Install " "$output"
    [ -f "$TMP_DIR/install.log" ]
}

@test "an --update plan never runs the installed binary to learn its version" {
    # A binary that hangs (a broken library, a wrapper waiting on a tty) would
    # stop the installer before the plan, --dry-run included.
    _cp_setup
    update_mode=true
    mkdir -p "$INSTALL_DIR/bin"
    printf '#!/bin/sh\ntouch "%s/ran"\necho "HelixScreen v1.2.1 (abc123)"\n' \
        "$BATS_TEST_TMPDIR" > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    run confirm_point pi v1.2.3
    [ ! -e "$BATS_TEST_TMPDIR/ran" ] || fail "the plan ran $INSTALL_DIR/bin/helix-screen"
    contains "  Install    v1.2.3 (stable)" "$output"
}

@test "sudo is asked once; refused stops with nothing changed; NoNewPrivileges goes on" {
    _cp_setup
    _has_no_new_privs() { return 1; }
    UI_TTY=0
    SUDO=sudo
    stub sudo 'exit 1'
    run confirm_point pi v1.2.3
    [ "$status" -eq 1 ]
    contains "nothing changed" "$output"
    [ ! -e "$TMP_DIR" ]

    : > "$BATS_TEST_TMPDIR/calls.log"
    stub sudo 'case "$1" in -n) exit 1 ;; -v) exit 0 ;; esac; exit 1'
    run confirm_point pi v1.2.3
    [ "$status" -eq 0 ]
    [ "$(grep -c '^sudo -v' "$BATS_TEST_TMPDIR/calls.log")" -eq 1 ]

    _has_no_new_privs() { return 0; }
    stub sudo 'exit 1'
    run confirm_point pi v1.2.3
    [ "$status" -eq 0 ]
    contains "Checked system" "$output"
}

@test "the payload root is recorded after the confirm point, not by mod_payload_mode_block" {
    HOST_MOD_ROOT="$BATS_TEST_TMPDIR/usr/data/config/mod"
    HELIX_MOD_PAYLOAD=1 HOST_SERVICE_MECHANISM=mod-managed uninstall_mode=false
    MOD_PAYLOAD_ROOT="" MOD_PAYLOAD_FLAG_GIVEN="" HOST_LEGACY_INSTALL_ROOT=""
    INSTALL_DIR="$BATS_TEST_TMPDIR/usr/data/config/mod_data/helixscreen"
    mkdir -p "$(host_mod_data)"
    mod_payload_mode_block
    [ ! -e "$(host_payload_root_record)" ]
    record_payload_root_if_payload
    [ "$(cat "$(host_payload_root_record)")" = "$INSTALL_DIR" ]
}

@test "Klipper down asks on the terminal device, and never on --dry-run, --yes or --update" {
    stub ps 'exit 0'
    HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty"
    printf 'n\n' > "$HELIX_TTY_DEVICE"
    local dry yes update want
    while read -r dry yes update want; do
        DRY_RUN="$dry" ASSUME_YES="$yes" update_mode="$update"
        run check_klipper_ecosystem k1 < /dev/null
        [ "$status" -eq "$want" ] || fail "dry=$dry yes=$yes update=$update: $status, want $want"
        if [ "$want" = 1 ]; then
            contains "Installation cancelled." "$output"
        else
            lacks "Continue anyway?" "$output"
            [ "$yes" = true ] || contains "Klipper does not appear to be running" "$output"
        fi
    done <<'EOF'
false false false 1
true false false 0
false true false 0
false false true 0
EOF
}

# The body of function $1 in file $2, comments stripped.
_fn_body() {
    awk -v fn="$1" '$0 ~ "^"fn"\\(\\) *\\{" {c=1} c{print} c&&/^\}/{exit}' "$2" | sed 's/#.*//'
}

@test "--clean goes ahead on one y at the prompt, or on --yes with no terminal" {
    _cp_setup
    clean_mode=true UI_TTY=1
    HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty"
    printf 'y\n' > "$HELIX_TTY_DEVICE"
    run confirm_point pi v1.2.3 < /dev/null
    [ "$status" -eq 0 ]
    [ "$(grep -c 'Continue?' <<< "$output")" -eq 1 ]
    contains "Checked system" "$output"
    UI_TTY=0 ASSUME_YES=true
    HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/no-tty"
    run confirm_point pi v1.2.3 < /dev/null
    [ "$status" -eq 0 ]
    contains "Checked system" "$output"
}

@test "tty_can_ask and tty_confirm survive a terminal that cannot open under dash and BusyBox ash" {
    local ran=0 sh
    for sh in dash "busybox ash"; do
        $sh -c : 2>/dev/null || continue
        ran=1
        run $sh -c "set -eu; . '$LIB/common.sh'; HELIX_TTY_DEVICE='$BATS_TEST_TMPDIR/no-tty' ASSUME_YES=false
            tty_can_ask < /dev/null || echo cannot-ask
            tty_confirm 'Continue?' n < /dev/null || echo default-no"
        [ "$status" -eq 0 ] || fail "$sh ended the script: $output"
        contains "cannot-ask" "$output"
        contains "default-no" "$output"
    done
    [ "$ran" -eq 1 ] || skip "neither dash nor BusyBox ash is installed"
}

@test "the libraries step says what apt installed or that it failed, and the install goes on" {
    _has_no_new_privs() { return 1; }
    _py_has_module() { return 0; }
    UI_TTY=0
    stub apt-get 'exit 1'
    MISSING_RUNTIME_DEPS="libdrm2"
    run install_runtime_deps pi
    [ "$status" -ne 0 ]
    local rc plat unzip libs want
    while IFS='|' read -r rc plat unzip libs want; do
        stub apt-get "exit $rc"
        platform="$plat" MISSING_UNZIP_PKG="$unzip" MISSING_RUNTIME_DEPS="$libs"
        run install_libraries_step
        [ "$status" -eq 0 ] || fail "$plat apt=$rc: step ended the install"
        contains "$want" "$output"
        [ "$rc" = 0 ] || lacks "Installed libraries" "$output"
    done <<'EOF'
1|pi||libdrm2|Installing libraries ... FAILED (continuing; see above)
1|x86|unzip||Installing libraries ... FAILED
0|pi||libdrm2|Installed libraries ... ok (libdrm2)
EOF
}

@test "the plan's sudo and KIAUH rows name only what sudo will really do" {
    _cp_setup
    _has_no_new_privs() { return 1; }
    DRY_RUN=true SUDO=sudo
    run confirm_point pi v1.2.3
    contains "  sudo       needed for: service, udev and polkit rules" "$output"
    MISSING_RUNTIME_DEPS="libdrm2"
    run confirm_point pi v1.2.3
    contains "  sudo       needed for: service, libraries, udev and polkit rules" "$output"

    MISSING_RUNTIME_DEPS="" KIAUH_DIR=/home/mks/kiauh/kiauh/extensions KIAUH_SUDO=1
    run confirm_point pi v1.2.3
    contains "  Add        KIAUH extension" "$output"
    contains "  sudo       needed for: service, KIAUH extension, udev and polkit rules" "$output"
    lacks "  KIAUH      found" "$output"

    KIAUH_DIR="" KIAUH_SUDO="" KIAUH_WRITE_SKIPPED=/home/mks/kiauh/kiauh/extensions SUDO=""
    run confirm_point pi v1.2.3
    lacks "KIAUH extension" "$output"
    contains "  KIAUH      found at /home/mks/kiauh/kiauh/extensions, not writable without sudo: extension skipped" "$output"

    _has_no_new_privs() { return 0; }
    SUDO=sudo
    run confirm_point pi v1.2.3
    [ "$status" -eq 0 ]
    lacks "  sudo " "$output"
}
