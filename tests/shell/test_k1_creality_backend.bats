#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOK="$WORKTREE_ROOT/assets/config/platform/hooks-k1.sh"
MODULE="$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh"
INIT_SRC="$WORKTREE_ROOT/config/creality-backend.init"

setup() {
    load helpers

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"

    export MOCK_ROOT="$BATS_TEST_TMPDIR/root"
    mkdir -p "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/usr/bin"

    detect_init_system() { INIT_SYSTEM="sysv"; }
    export -f detect_init_system
    INIT_SYSTEM="sysv"
    K1_FIRMWARE="stock_klipper"
    platform="k1"
    PREVIOUS_UI_SCRIPT=""
    SERVICE_NAME="helixscreen"

    # Source the production module with the absolute paths it hardcodes
    # redirected into MOCK_ROOT, so the real functions run against a fake root.
    local patched="$BATS_TEST_TMPDIR/competing_uis.sh"
    sed -e "s|/etc/init.d/|$MOCK_ROOT/etc/init.d/|g" \
        "$MODULE" > "$patched"
    unset _HELIX_COMPETING_UIS_SOURCED
    # shellcheck disable=SC1090
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$patched"

    kill_process_by_name() { return 1; }
    export -f kill_process_by_name

    # Neutralize the SSH-safety arm: it probes for dropbear by pidof and
    # starts the real binary when it finds one, which is off-topic here (and
    # pidof without a mock trips the suite sandbox).
    ensure_k1_ssh() { :; }
    export -f ensure_k1_ssh
}

capture_logs() {
    log_warn() { echo "WARN $*" >> "$BATS_TEST_TMPDIR/log"; }
    log_info() { echo "INFO $*" >> "$BATS_TEST_TMPDIR/log"; }
    export -f log_warn log_info
}

# Write an executable stock S99start_app into the mock root.
write_stock_start_app() {
    local s="$MOCK_ROOT/etc/init.d/S99start_app"
    printf '#!/bin/sh\necho stock stop\n' > "$s"
    chmod +x "$s"
}

# A redirected copy of the shipped init script: every absolute path it touches
# (binaries, dirs, symlinks) lands under MOCK_ROOT, and the PATH hardening is
# dropped so mocked pidof/killall on the test PATH win over the host's.
redirected_init_script() {
    sed -e "s|/usr/sbin:/usr/bin:/sbin:/bin:||" \
        -e "s|/usr/bin/|$MOCK_ROOT/usr/bin/|g" \
        -e "s|/usr/share/frontend|$MOCK_ROOT/usr/share/frontend|g" \
        -e "s|/etc/sysConfig|$MOCK_ROOT/etc/sysConfig|g" \
        -e "s|/tmp/creality|$MOCK_ROOT/tmp/creality|g" \
        "$INIT_SRC"
}

# The init script backgrounds each server, so `start` can return before a
# launch reaches the log. Wait for at least <n> launches, bounded.
wait_for_launches() { # <n>
    local i
    for i in $(seq 1 50); do
        [ "$(grep -c "launched" "$BATS_TEST_TMPDIR/servers.log" 2>/dev/null)" -ge "$1" ] && return 0
        sleep 0.1
    done
    return 1
}

# Fake backend binaries that record their launch.
write_fake_servers() {
    local name
    for name in master-server app-server web-server; do
        printf '#!/bin/sh\necho "launched %s" >> "%s/servers.log"\n' "$name" "$BATS_TEST_TMPDIR" \
            > "$MOCK_ROOT/usr/bin/$name"
        chmod +x "$MOCK_ROOT/usr/bin/$name"
    done
}

# Monitor respawns display-server, so it dies first.
@test "k1 runtime hook: kills the framebuffer contenders only and disables S99start_app" {
    write_stock_start_app
    local hook="$BATS_TEST_TMPDIR/hooks-k1.sh" kills="$BATS_TEST_TMPDIR/kills.log"
    sed -e "s|/etc/init.d/|$MOCK_ROOT/etc/init.d/|g" -e "s|/usr/data/|$MOCK_ROOT/usr/data/|g" "$HOOK" > "$hook"
    mock_command_script "killall" "echo \"\$@\" >> '$kills'"

    run sh -c '. "$1"; _ensure_ssh_running() { :; }; platform_stop_competing_uis' sh "$hook"
    [ "$status" -eq 0 ]
    [ "$(cat "$kills")" = "boot_display
Monitor
display-server" ] || fail "killed: $(cat "$kills")"
    [ ! -x "$MOCK_ROOT/etc/init.d/S99start_app" ]
}

@test "k1 stop: kills Monitor then display-server only, and disables and records S99start_app" {
    local kills="$BATS_TEST_TMPDIR/kills.log"
    write_stock_start_app
    kill_process_by_name() { echo "$1" >> "$kills"; return 0; }
    export -f kill_process_by_name

    found_any=false
    run stop_k1_stock_competing_uis
    [ "$status" -eq 0 ]

    [ "$(cat "$kills")" = "Monitor
display-server" ] || fail "killed: $(cat "$kills")"
    [ ! -x "$MOCK_ROOT/etc/init.d/S99start_app" ]
    grep -qF "sysv-chmod:$MOCK_ROOT/etc/init.d/S99start_app" "$DISABLED_SERVICES_FILE"
}

@test "k1 install: installs, enables, records and starts the backend script" {
    write_fake_servers
    redirected_init_script > "$INSTALL_DIR/config/creality-backend.init"
    mock_command_script "pidof" "exit 1"

    run install_k1_creality_backend
    [ "$status" -eq 0 ]

    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend"
    [ -x "$dest" ]
    grep -qF "sysv-created:$dest" "$DISABLED_SERVICES_FILE"
    # Started within the install: the fake trio recorded their launch.
    wait_for_launches 3
    for name in master-server app-server web-server; do
        grep -q "launched $name" "$BATS_TEST_TMPDIR/servers.log"
    done
}

@test "k1 install: no-op when the enable flag is off" {
    redirected_init_script > "$INSTALL_DIR/config/creality-backend.init"
    K1_CREALITY_BACKEND_ENABLED=0

    run install_k1_creality_backend
    [ "$status" -eq 0 ]
    [ ! -e "$MOCK_ROOT/etc/init.d/S99creality-backend" ]
    [ ! -f "$DISABLED_SERVICES_FILE" ]
}

# answer: what the terminal gives ("-" is no terminal). found: whether the stock
# script would start the servers. want: the choice the install leaves; asked: whether
# a person made it, which is what gets written down.
@test "k1 install: asks once on a terminal, else keeps the services as found; an update never asks" {
    mock_command_script "pidof" "exit 1"
    redirected_init_script > "$INSTALL_DIR/config/creality-backend.init"
    local env="$INSTALL_DIR/config/helixscreen.env" stock="$MOCK_ROOT/etc/init.d/S99start_app"
    local prompt="$BATS_TEST_TMPDIR/prompt" answer found mode want asked shown
    while read -r answer found mode want asked shown; do
        rm -f "$env" "$DISABLED_SERVICES_FILE" "$MOCK_ROOT/etc/init.d/S99creality-backend"
        unset K1_CREALITY_BACKEND_ENABLED K1_CREALITY_BACKEND_ASKED
        update_mode=false ASSUME_YES=false DRY_RUN=false
        write_stock_start_app
        [ "$found" = on ] || chmod -x "$stock"
        HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/tty"
        printf '%b' "$answer" > "$HELIX_TTY_DEVICE"
        case "$answer" in
            -) HELIX_TTY_DEVICE="$BATS_TEST_TMPDIR/no-tty" ;;
            eof) : > "$HELIX_TTY_DEVICE" ;;
        esac
        case "$mode" in
            update) update_mode=true ;;
            yes) ASSUME_YES=true ;;
            dry) DRY_RUN=true ;;
            saved) printf 'K1_CREALITY_BACKEND_ENABLED=1\n' > "$env" ;;
        esac

        ask_k1_creality_backend 2> "$prompt" < /dev/null
        local row="answer=$answer found=$found mode=$mode"
        [ "$(grep -c 'Keep Creality Print' "$prompt")" = "$shown" ] || fail "$row: prompt $(cat "$prompt")"
        [ "${K1_CREALITY_BACKEND_ENABLED:-none}" = "$want" ] || fail "$row: ${K1_CREALITY_BACKEND_ENABLED:-none}"
        [ "${K1_CREALITY_BACKEND_ASKED:-0}" = "$asked" ] || fail "$row: asked"
        [ "$asked" = 1 ] || continue
        install_k1_creality_backend
        grep -qx "K1_CREALITY_BACKEND_ENABLED=$want" "$env" || fail "$row: answer not saved"
    done <<'EOF'
\n on new 1 1 1
\n off new 0 1 1
n\n on new 0 1 1
y\n off new 1 1 1
eof on new 1 0 1
- on new 1 0 0
- off new 0 0 0
n\n on yes 1 0 0
n\n on dry 1 0 0
n\n on saved none 0 0
n\n on update none 0 0
EOF
}

# What Settings > System runs. The exit status is what the machine does afterwards,
# so a server that will not stop, or none that starts, is a failure.
@test "k1 settings script: on and off apply and save the choice, and fail when the servers do not follow" {
    write_fake_servers
    redirected_init_script > "$INSTALL_DIR/config/creality-backend.init"
    mkdir -p "$INSTALL_DIR/scripts"
    local script="$INSTALL_DIR/scripts/k1-creality-services.sh" dest="$MOCK_ROOT/etc/init.d/S99creality-backend"
    local env="$INSTALL_DIR/config/helixscreen.env" servers="$BATS_TEST_TMPDIR/servers.log"
    sed "s|/usr/sbin:/usr/bin:/sbin:/bin:||" "$WORKTREE_ROOT/scripts/k1-creality-services.sh" > "$script"
    cp "$WORKTREE_ROOT/scripts/lib/installer/common.sh" "$BATS_TEST_TMPDIR/competing_uis.sh" "$INSTALL_DIR/scripts/"
    # Platform detection reads the host; what it answers is the case's to say.
    printf 'detect_platform() { echo "$PRINTER"; }\ndetect_k1_firmware() { echo "$FIRMWARE"; }\n' \
        > "$INSTALL_DIR/scripts/platform.sh"
    export PRINTER=k1 FIRMWARE=stock_klipper
    mock_command_script "sleep" "exec /bin/sleep 0.1"

    # A launch in the log is a server running; no process has this PID.
    mock_command_script "pidof" "[ -e '$servers' ] && echo 99999999"
    run sh "$script" on
    [ "$status" -eq 0 ] || fail "$output"
    [ -x "$dest" ]
    grep -qx 'K1_CREALITY_BACKEND_ENABLED=1' "$env"

    run sh "$script" off
    [ "$status" -ne 0 ] || fail "servers still running reported as off"
    mock_command_script "pidof" "exit 1"
    run sh "$script" off
    [ "$status" -eq 0 ] || fail "$output"
    [ ! -x "$dest" ]
    grep -qx 'K1_CREALITY_BACKEND_ENABLED=0' "$env"

    run sh "$script" on
    [ "$status" -ne 0 ] || fail "no server running reported as on"
    run sh "$script" "on; off"
    [ "$status" -eq 2 ]

    # Followed, but nowhere to keep the choice.
    printf 'K1_CREALITY_BACKEND_ENABLED=1\n' > "$env"
    TMP_DIR="$BATS_TEST_TMPDIR/no-such-dir" run sh "$script" off
    [ "$status" -eq 3 ] || fail "unsaved choice: $status $output"

    # Refused: a K2 has a web-server of its own, and Simple AF has none of these.
    chmod +x "$dest"
    local refused
    for refused in "k2 stock_klipper" "k1 simple_af"; do
        PRINTER="${refused% *}" FIRMWARE="${refused#* }" run sh "$script" off
        [ "$status" -ne 0 ] && [ -x "$dest" ] || fail "acted on $refused"
    done
}

# An update runs the same install step again. What the user did to the script
# after the first install (turned it off by hand, or wrote the setting) decides
# whether the update brings the backend back; only an explicit 1 overrides it.
@test "k1 update: an off backend stays off and is not started; 1 turns it back on" {
    write_fake_servers
    redirected_init_script > "$INSTALL_DIR/config/creality-backend.init"
    mock_command_script "pidof" "exit 1"
    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend" env="$INSTALL_DIR/config/helixscreen.env" servers="$BATS_TEST_TMPDIR/servers.log" how
    : > "$MOCK_ROOT/etc/init.d/S99helixscreen" # an update runs on an installed HelixScreen
    install_k1_creality_backend
    [ -x "$dest" ]
    wait_for_launches 3 # a late one would read as started by the update
    unset K1_CREALITY_BACKEND_ENABLED # one process, one run: each update starts without it

    for how in chmod delete saved-0 saved-0-comment; do
        rm -f "$servers" "$env"
        redirected_init_script > "$dest"
        chmod +x "$dest"
        case "$how" in
            chmod) chmod -x "$dest" ;;
            delete) rm -f "$dest" ;;
            saved-0) printf 'K1_CREALITY_BACKEND_ENABLED=0\n' > "$env" ;;
            saved-0-comment) printf 'export K1_CREALITY_BACKEND_ENABLED = "0"  # off\n' > "$env" ;;
        esac
        for _ in 1 2; do # the second update proves the choice itself was kept
            run install_k1_creality_backend
            [ "$status" -eq 0 ]
            [ ! -x "$dest" ] || fail "$how: update made the script executable"
            sleep 0.3
            [ ! -e "$servers" ] || fail "$how: update started the servers"
        done
        [ "$(_k1_backend_saved_choice)" = 0 ] || fail "$how: choice not saved"
    done

    K1_CREALITY_BACKEND_ENABLED=1 install_k1_creality_backend
    [ -x "$dest" ]
    wait_for_launches 3
    grep -qx 'K1_CREALITY_BACKEND_ENABLED=1' "$env"

    # The shared apply step turns a running backend off without a reboot.
    local kills="$BATS_TEST_TMPDIR/kills.log" bad
    kill_process_by_name() { echo "$1" >> "$kills"; return 0; }
    apply_k1_creality_backend 0 save
    [ "$(sort "$kills" | tr '\n' ' ')" = "app-server master-server web-server " ] || fail "stopped: $(cat "$kills")"
    [ ! -x "$dest" ]
    grep -qx 'K1_CREALITY_BACKEND_ENABLED=0' "$env"

    # It refuses anything but 0 or 1, and any printer but a stock or Helper
    # Script K1 (a K2 has a web-server of its own), changing nothing.
    : > "$kills"
    chmod +x "$dest"
    for bad in "" 2 on; do
        run apply_k1_creality_backend "$bad" save
        [ "$status" -ne 0 ] || fail "'$bad' accepted"
    done
    run apply_k1_creality_backend 0 # a caller that forgot to say save
    [ "$status" -ne 0 ] || fail "no save accepted"
    K1_FIRMWARE=simple_af
    run apply_k1_creality_backend 0 save
    [ "$status" -ne 0 ]
    K1_FIRMWARE=""
    run apply_k1_creality_backend 0 save
    [ "$status" -ne 0 ]
    [ ! -s "$kills" ] && [ -x "$dest" ] || fail "a refused call changed something"
    K1_FIRMWARE=stock_klipper

    # A failed step is reported: a payload without the init script.
    rm -f "$INSTALL_DIR/config/creality-backend.init"
    run apply_k1_creality_backend 1 resolved
    [ "$status" -ne 0 ]
}

@test "k1 update: the uninstall entry for the script is dropped, so a kept-config reinstall installs" {
    write_fake_servers
    redirected_init_script > "$INSTALL_DIR/config/creality-backend.init"
    mock_command_script "pidof" "exit 1"
    mock_command_script "killall" "exit 0"
    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend"
    install_k1_creality_backend
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
    reenable_disabled_services
    [ ! -e "$dest" ]
    unset K1_CREALITY_BACKEND_ENABLED

    install_k1_creality_backend
    [ -x "$dest" ]

    # A ledger entry that outlived an uninstall or a firmware restore (no
    # HelixScreen init script) is not the user turning the script off.
    rm -f "$dest" "$MOCK_ROOT/etc/init.d/S99helixscreen" "$INSTALL_DIR/config/helixscreen.env"
    echo "sysv-created:$dest" > "$DISABLED_SERVICES_FILE"
    unset K1_CREALITY_BACKEND_ENABLED
    install_k1_creality_backend
    [ -x "$dest" ]
    [ -z "$(_k1_backend_saved_choice)" ]
}

@test "k1 update: a failed write leaves helixscreen.env as it was" {
    local env="$INSTALL_DIR/config/helixscreen.env"
    printf 'HELIX_LOG_LEVEL=debug\nK1_CREALITY_BACKEND_ENABLED=1\n' > "$env"
    mock_command_script "tee" ': > "${1:-/dev/null}"; exit 1'
    capture_logs

    run _k1_backend_save_choice 0
    [ "$status" -ne 0 ]
    [ "$(cat "$env")" = "HELIX_LOG_LEVEL=debug
K1_CREALITY_BACKEND_ENABLED=1" ]
    grep -q "WARN.*Could not save" "$BATS_TEST_TMPDIR/log"
    [ -z "$(ls "$INSTALL_DIR/config" | grep k1tmp)" ]

    # No room for the new copy, replace branch and append branch alike: the
    # original stays, the call returns 1, a warning is logged.
    local before keyless=$'HELIX_LOG_LEVEL=debug' how
    for how in "$(cat "$env")" "$keyless"; do
        printf '%s\n' "$how" > "$env"
        before="$(cat "$env")"
        : > "$BATS_TEST_TMPDIR/log"
        TMP_DIR="$BATS_TEST_TMPDIR/no-such-dir" run _k1_backend_save_choice 0
        [ "$status" -eq 1 ]
        [ "$(cat "$env")" = "$before" ] || fail "cut-short copy replaced the file"
        grep -q "WARN.*Could not save" "$BATS_TEST_TMPDIR/log"
    done
    rm -f "$BATS_TEST_TMPDIR/bin/tee"
    # A write that dies partway leaves a cut-short copy of the right size
    # for its own check: it must not replace the file either.
    printf 'HELIX_LOG_LEVEL=debug\nK1_CREALITY_BACKEND_ENABLED=1\nHELIX_NICE=5\n' > "$env"
    mock_command_script "sed" 'case "$1" in -n) exec /usr/bin/sed "$@" ;; esac; echo "HELIX_LOG_LEVEL=debug"; exit 1'
    before="$(<"$env")"
    run _k1_backend_save_choice 0
    [ "$status" -eq 1 ] && [ "$(<"$env")" = "$before" ] || fail "partial sed write replaced the file"
    printf 'HELIX_LOG_LEVEL=debug\nHELIX_NICE=5\n' > "$env"
    mock_command_script "cat" 'echo "HELIX_LOG_LEVEL=debug"; exit 1'
    before="$(<"$env")"
    run _k1_backend_save_choice 0
    [ "$status" -eq 1 ] && [ "$(<"$env")" = "$before" ] || fail "partial cat write replaced the file"
    rm -f "$BATS_TEST_TMPDIR/bin/sed" "$BATS_TEST_TMPDIR/bin/cat"
    # The callers guard the status: a failed save never ends the install.
    K1_CREALITY_BACKEND_ENABLED=0 TMP_DIR="$BATS_TEST_TMPDIR/no-such-dir" run resolve_k1_creality_backend
    [ "$status" -eq 0 ]
}

@test "k1 init script: start does nothing while helixscreen.env saves 0" {
    write_fake_servers
    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend" env="$BATS_TEST_TMPDIR/helixscreen.env"
    redirected_init_script > "$dest"
    chmod +x "$dest"
    mock_command_script "pidof" "exit 1"
    printf 'K1_CREALITY_BACKEND_ENABLED="0" # off\n' > "$env"

    HELIX_ENV_FILE="$env" run "$dest" start
    [ "$status" -eq 0 ]
    sleep 0.3
    [ ! -e "$BATS_TEST_TMPDIR/servers.log" ]

    printf 'K1_CREALITY_BACKEND_ENABLED=1\n' > "$env"
    HELIX_ENV_FILE="$env" run "$dest" start
    wait_for_launches 3
}

@test "k1 install: warns and continues when the asset is missing" {
    capture_logs
    mock_command_script "pidof" "exit 1"

    run install_k1_creality_backend
    [ "$status" -eq 0 ]
    grep -q "WARN.*creality-backend.init missing" "$BATS_TEST_TMPDIR/log"
    [ ! -e "$MOCK_ROOT/etc/init.d/S99creality-backend" ]
}

@test "k1 install: reached from the install flow on platform k1" {
    # The functions are worthless if nothing invokes them. Pin the call sites.
    grep -q 'install_k1_creality_backend' "$WORKTREE_ROOT/scripts/lib/installer/main.sh"
    grep -q 'ask_k1_creality_backend' "$WORKTREE_ROOT/scripts/lib/installer/main.sh"
}

# A firmware variant without one of the trio still gets the other two.
@test "k1 init script: start launches each server present exactly once" {
    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend" log="$BATS_TEST_TMPDIR/servers.log" missing count
    redirected_init_script > "$dest"
    chmod +x "$dest"
    for missing in app-server ""; do
        write_fake_servers
        [ -z "$missing" ] || rm "$MOCK_ROOT/usr/bin/$missing"
        rm -f "$log"
        count=$([ -z "$missing" ] && echo 3 || echo 2)
        mock_command_script "pidof" "exit 1"
        run "$dest" start
        [ "$status" -eq 0 ] && wait_for_launches "$count" || fail "missing '$missing': $output"

        # A second start with everything reported running launches nothing new.
        mock_command_script "pidof" "echo 123; exit 0"
        run "$dest" start
        [ "$status" -eq 0 ] && [ "$(sort -u "$log" | wc -l)" -eq "$count" ] && [ "$(wc -l < "$log")" -eq "$count" ] ||
            fail "missing '$missing': $(cat "$log")"
        [ -z "$missing" ] || refute_grep "launched $missing" "$log"
    done
}

@test "k1 init script: start recreates the stock preamble dirs and symlinks" {
    write_fake_servers
    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend"
    redirected_init_script > "$dest"
    chmod +x "$dest"
    mock_command_script "pidof" "exit 1"

    run "$dest" start
    [ "$status" -eq 0 ]

    [ -d "$MOCK_ROOT/tmp/creality/local_gcode/thumbnail" ]
    [ -d "$MOCK_ROOT/tmp/creality/original" ]
    [ -L "$MOCK_ROOT/usr/share/frontend/downloads/thumbnail" ]
    [ -L "$MOCK_ROOT/usr/share/frontend/downloads/original" ]
    [ -d "$MOCK_ROOT/etc/sysConfig/defData" ]
}

@test "k1 init script: stop kills only the trio" {
    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend" kills="$BATS_TEST_TMPDIR/kills.log"
    redirected_init_script > "$dest"
    chmod +x "$dest"
    mock_command_script "killall" "echo \"\$@\" >> '$kills'"

    run "$dest" stop
    [ "$status" -eq 0 ]

    for name in master-server app-server web-server; do
        grep -qx "$name" "$kills"
    done
    [ "$(wc -l < "$kills")" -eq 3 ]
}

@test "k1 init script: status follows pidof" {
    local dest="$MOCK_ROOT/etc/init.d/S99creality-backend"
    redirected_init_script > "$dest"
    chmod +x "$dest"

    mock_command_script "pidof" "echo 4242; exit 0"
    run "$dest" status
    [ "$status" -eq 0 ]
    contains "master-server is running (PID 4242)" "$output"

    mock_command_script "pidof" "exit 1"
    run "$dest" status
    [ "$status" -ne 0 ]
    contains "master-server is not running" "$output"
}
