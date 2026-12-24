#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOK="$WORKTREE_ROOT/assets/config/platform/hooks-k2.sh"
MODULE="$WORKTREE_ROOT/scripts/lib/installer/service.sh"
MAIN_MODULE="$WORKTREE_ROOT/scripts/lib/installer/main.sh"
INIT_SRC="$WORKTREE_ROOT/config/k2-webserver.init"
SHIM_SRC="$WORKTREE_ROOT/config/helixscreen-k2-procd-shim.sh"

setup() {
    load helpers

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export DISABLED_SERVICES_FILE="$INSTALL_DIR/config/.disabled_services"

    export MOCK_ROOT="$BATS_TEST_TMPDIR/root"
    mkdir -p "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/etc/rc.d" \
             "$MOCK_ROOT/usr/bin" "$MOCK_ROOT/var/run"

    write_fake_rc_common

    SUDO=""
    export SUDO
    platform="k2"

    local patched="$BATS_TEST_TMPDIR/service.sh"
    sed -e "s|/etc/init.d/|$MOCK_ROOT/etc/init.d/|g" \
        -e "s|/etc/rc.d/|$MOCK_ROOT/etc/rc.d/|g" \
        -e "s|/etc/rc\.common|$MOCK_ROOT/etc/rc.common|g" \
        "$MODULE" > "$patched"
    unset _HELIX_SERVICE_SOURCED
    # shellcheck disable=SC1090
    . "$patched"

    record_disabled_service() {
        echo "$1:$2" >> "$DISABLED_SERVICES_FILE"
    }
    log_info() { echo "INFO $*" >> "$BATS_TEST_TMPDIR/log"; }
    log_warn() { echo "WARN $*" >> "$BATS_TEST_TMPDIR/log"; }
    log_error() { echo "ERROR $*" >> "$BATS_TEST_TMPDIR/log"; }
    log_success() { echo "OK $*" >> "$BATS_TEST_TMPDIR/log"; }
    export -f record_disabled_service log_info log_warn log_error log_success
}

write_fake_rc_common() {
    cat > "$MOCK_ROOT/etc/rc.common" << RC_EOF
#!/bin/sh
script="\$1"
action="\${2:-boot}"
name=\$(basename "\$script")
. "\$script"
instances="$MOCK_ROOT/var/run/procd-instances/\$name"
instance_params="$MOCK_ROOT/var/run/procd-params-\$name"
kill_instances() {
    [ -f "\$instances" ] || return 0
    _killed=""
    while IFS= read -r pf; do
        [ -f "\$pf" ] || continue
        _ip=\$(cat "\$pf" 2>/dev/null)
        [ -n "\$_ip" ] && kill "\$_ip" 2>/dev/null && _killed="\$_killed \$_ip"
    done < "\$instances"
    rm -f "\$instances"
    # procd's stop returns once the instance has exited. Wait for it, up to
    # 20s, so a loaded host's slow exit is never read as a survivor.
    for _kp in \$_killed; do
        _n=0
        while kill -0 "\$_kp" 2>/dev/null && [ "\$_n" -lt 80 ]; do
            sleep 0.25
            _n=\$((_n + 1))
        done
    done
    return 0
}
procd_open_instance() {
    : > "\$instance_params"
    rm -f "\$instances"
}
procd_set_param() {
    case "\$1" in
        command) shift; printf 'command %s\n' "\$*" >> "\$instance_params" ;;
        respawn) shift; printf 'respawn %s\n' "\$*" >> "\$instance_params" ;;
        env)     shift; printf 'env %s\n' "\$*" >> "\$instance_params" ;;
    esac
    return 0
}
procd_close_instance() {
    _cmd=\$(sed -n 's/^command //p' "\$instance_params" | tail -n 1)
    [ -n "\$_cmd" ] || return 0
    "\$_cmd" >/dev/null 2>&1 &
    _pid=\$!
    _pidfile="$MOCK_ROOT/var/run/procd-\$name.pid"
    echo "\$_pid" > "\$_pidfile"
    mkdir -p "$MOCK_ROOT/var/run/procd-instances"
    echo "\$_pidfile" > "\$instances"
    return 0
}
case "\$action" in
    enable)
        mkdir -p "$MOCK_ROOT/etc/rc.d"
        [ -n "\$START" ] && ln -sfn "../init.d/\$name" "$MOCK_ROOT/etc/rc.d/S\$START\$name"
        [ -n "\$STOP" ] && ln -sfn "../init.d/\$name" "$MOCK_ROOT/etc/rc.d/K\$STOP\$name"
        exit 0
        ;;
    disable)
        rm -f "$MOCK_ROOT"/etc/rc.d/S??"\$name" "$MOCK_ROOT"/etc/rc.d/K??"\$name"
        ;;
    start)
        if [ "\$USE_PROCD" = 1 ]; then
            start_service
            exit 0
        fi
        command -v start >/dev/null 2>&1 && start
        ;;
    stop)
        if [ "\$USE_PROCD" = 1 ]; then
            kill_instances
            exit 0
        fi
        kill_instances
        command -v stop >/dev/null 2>&1 && stop
        ;;
    restart)
        if [ "\$USE_PROCD" = 1 ]; then
            kill_instances
            start_service
            exit 0
        fi
        command -v restart >/dev/null 2>&1 && restart
        ;;
    status)
        if [ "\$USE_PROCD" = 1 ]; then
            if [ -f "\$instances" ]; then
                while IFS= read -r pf; do
                    _p=\$(cat "\$pf" 2>/dev/null)
                    if [ -n "\$_p" ] && kill -0 "\$_p" 2>/dev/null; then
                        echo "running (PID \$_p)"
                        exit 0
                    fi
                done < "\$instances"
            fi
            echo "stopped"
            exit 1
        fi
        command -v status >/dev/null 2>&1 && status
        ;;
    *)
        command -v "\$action" >/dev/null 2>&1 && "\$action"
        ;;
esac
RC_EOF
    chmod +x "$MOCK_ROOT/etc/rc.common"
}

# Repoint an rc.common script's shebang at the fake rc.common, so a file
# written with the device spelling executes on the test host (which has no
# /etc/rc.common).
repoint_rc_common_shebang() {
    sed -i "s|#!/bin/sh /etc/rc.common|#!/bin/sh $MOCK_ROOT/etc/rc.common|" "$1"
}

# A redirected copy of the shipped init script: the shebang points at the
# fake rc.common, every absolute path it touches lands under MOCK_ROOT, and
# the PATH hardening is dropped so mocked pidof on the test PATH wins.
redirected_init_script() {
    local out="$BATS_TEST_TMPDIR/k2-webserver.init.redirected"
    sed -e "s|/usr/sbin:/usr/bin:/sbin:/bin:||" \
        -e "s|/usr/bin/web-server|$MOCK_ROOT/usr/bin/web-server|g" \
        "$INIT_SRC" > "$out"
    repoint_rc_common_shebang "$out"
    cat "$out"
}

# A web-server that logs its launch, notes its pid and takes a second to die, so
# a stop that does not wait is caught. It closes fd 3, which bats waits on.
write_fake_webserver() {
    printf '#!/bin/sh\nexec 3>&-\necho $$ > "%s/webserver.pid"\necho "launched web-server" >> "%s/servers.log"\ntrap "kill \\$! 2>/dev/null; sleep 1; exit 0" TERM\nsleep 30 & wait\n' \
        "$BATS_TEST_TMPDIR" "$BATS_TEST_TMPDIR" \
        > "$MOCK_ROOT/usr/bin/web-server"
    chmod +x "$MOCK_ROOT/usr/bin/web-server"
}

# The launch line is written by the background child, so poll for the count.
await_launch_count() {
    local want="$1" got=""
    # 20s: under a full parallel bats run the restart's second launch can take
    # well over 5s. A match returns at once, so the bound costs a passing run nothing.
    for _ in $(seq 80); do
        got="$(grep -c "launched web-server" "$BATS_TEST_TMPDIR/servers.log" || true)"
        [ "$got" -eq "$want" ] && return 0
        sleep 0.25
    done
    echo "expected $want launched web-server lines, saw $got:" >&2
    cat "$BATS_TEST_TMPDIR/servers.log" >&2
    return 1
}

# Stateful pidof stand-in: reports web-server alive when a tracked
# instance pid (procd's record) or the stub's own pidfile names a live
# process — the same question real pidof answers for the guards.
mock_pidof_webserver() {
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/pidof" << PIDOF_EOF
#!/bin/sh
[ "\$1" = web-server ] || exit 1
if [ -f "$MOCK_ROOT/var/run/procd-instances/helix-k2-webserver" ]; then
    while IFS= read -r pf; do
        p=\$(cat "\$pf" 2>/dev/null)
        if [ -n "\$p" ] && kill -0 "\$p" 2>/dev/null; then
            echo "\$p"
            exit 0
        fi
    done < "$MOCK_ROOT/var/run/procd-instances/helix-k2-webserver"
fi
# A bare-launched stub (no procd record) is still visible by name to a
# real pidof; the stub's own pidfile models that.
if [ -f "$BATS_TEST_TMPDIR/webserver.pid" ]; then
    p=\$(cat "$BATS_TEST_TMPDIR/webserver.pid" 2>/dev/null)
    if [ -n "\$p" ] && kill -0 "\$p" 2>/dev/null; then
        echo "\$p"
        exit 0
    fi
fi
exit 1
PIDOF_EOF
    chmod +x "$BATS_TEST_TMPDIR/bin/pidof"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
}

# Mark the running web-server as an instance the stock app service's stop
# takes down: the hook's /etc/init.d/app stop runs killall -9 over the
# stock set, ours included.
seed_app_tracks_webserver() {
    mkdir -p "$MOCK_ROOT/var/run/procd-instances"
    echo "$MOCK_ROOT/var/run/procd-helix-k2-webserver.pid" \
        > "$MOCK_ROOT/var/run/procd-instances/app"
}

# A path-redirected copy of the runtime hook: every absolute path it touches
# lands under MOCK_ROOT.
redirected_hook() {
    sed -e "s|/etc/init.d/|$MOCK_ROOT/etc/init.d/|g" \
        -e "s|/usr/bin/web-server|$MOCK_ROOT/usr/bin/web-server|g" \
        "$HOOK"
}

# Run the hook's stop path the way S99helixscreen start does at every boot
# and service restart.
run_hook_stop_competing_uis() {
    local patched="$BATS_TEST_TMPDIR/hooks-k2.sh"
    redirected_hook > "$patched"
    # shellcheck disable=SC1090
    . "$patched"
    platform_stop_competing_uis
}

# An executable stock app service in the mock root. START/STOP mirror the
# stock script's own directives: enabling it on the device produces both
# S99app and K01app.
write_stock_app_service() {
    printf '#!/bin/sh /etc/rc.common\nSTART=99\nSTOP=01\nDEPEND=done\n' > "$MOCK_ROOT/etc/init.d/app"
    chmod +x "$MOCK_ROOT/etc/init.d/app"
    repoint_rc_common_shebang "$MOCK_ROOT/etc/init.d/app"
}

# The shim asset staged where install_procd_shim_k2 looks for it, its
# shebang repointed at the fake rc.common the way a deployed /etc/init.d
# script resolves on the device.
write_shim_source() {
    cp "$SHIM_SRC" "$INSTALL_DIR/config/helixscreen-k2-procd-shim.sh"
    repoint_rc_common_shebang "$INSTALL_DIR/config/helixscreen-k2-procd-shim.sh"
}

@test "k2 init script: start registers one forever-respawning instance, once, and skips a missing binary" {
    local dest="$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    redirected_init_script > "$dest"
    chmod +x "$dest"
    mock_pidof_webserver

    # A firmware without the Creality stack boots clean and registers nothing.
    run "$dest" start
    [ "$status" -eq 0 ]
    [ ! -f "$MOCK_ROOT/var/run/procd-instances/helix-k2-webserver" ]

    write_fake_webserver
    run "$dest" start
    [ "$status" -eq 0 ]
    await_launch_count 1
    kill -0 "$(cat "$MOCK_ROOT/var/run/procd-helix-k2-webserver.pid")"
    # Respawn retry 0 is forever: a bounded retry leaves the LAN interface dark.
    [ "$(cat "$MOCK_ROOT/var/run/procd-params-helix-k2-webserver")" = \
        "command $MOCK_ROOT/usr/bin/web-server
env HOME=/root
respawn 3600 5 0" ]

    run "$dest" start
    [ "$status" -eq 0 ]
    await_launch_count 1
}

@test "k2 install: enables and records the carve-out, only on a K2 with the stock app, unstarted" {
    write_fake_webserver
    redirected_init_script > "$INSTALL_DIR/config/k2-webserver.init"
    local dest="$MOCK_ROOT/etc/init.d/helix-k2-webserver"

    # No /etc/init.d/app means no stock set to carve out of.
    run install_k2_webserver_backend k2
    [ "$status" -eq 0 ]
    [ ! -e "$dest" ]
    write_stock_app_service
    run install_k2_webserver_backend pi
    [ "$status" -eq 0 ]
    [ ! -e "$dest" ]
    [ ! -f "$DISABLED_SERVICES_FILE" ]

    run install_k2_webserver_backend k2
    [ "$status" -eq 0 ]
    [ -x "$dest" ]
    grep -qF "sysv-created:$dest" "$DISABLED_SERVICES_FILE"
    [ "$(readlink "$MOCK_ROOT/etc/rc.d/S99helix-k2-webserver")" = "../init.d/helix-k2-webserver" ]
    [ "$(readlink "$MOCK_ROOT/etc/rc.d/K01helix-k2-webserver")" = "../init.d/helix-k2-webserver" ]
    [ ! -f "$BATS_TEST_TMPDIR/servers.log" ]
}

@test "k2 start half: brings the carve-out up and stays non-fatal when it cannot" {
    write_fake_webserver
    write_stock_app_service
    redirected_init_script > "$INSTALL_DIR/config/k2-webserver.init"
    install_k2_webserver_backend k2
    mock_pidof_webserver

    run start_k2_webserver_backend k2
    [ "$status" -eq 0 ]
    grep -q "launched web-server" "$BATS_TEST_TMPDIR/servers.log"

    # No-op off K2 and without the installed script.
    run start_k2_webserver_backend pi
    [ "$status" -eq 0 ]
    rm -f "$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    run start_k2_webserver_backend k2
    [ "$status" -eq 0 ]

    # A failing start warns and returns 0, leaving respawn and the boot
    # entry as the recovery paths.
    redirected_init_script > "$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    chmod +x "$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    printf '#!/bin/sh\nexit 1\n' > "$MOCK_ROOT/etc/rc.common"
    chmod +x "$MOCK_ROOT/etc/rc.common"
    run start_k2_webserver_backend k2
    [ "$status" -eq 0 ]
    grep -q "WARN.*start failed" "$BATS_TEST_TMPDIR/log"
}

@test "k2 install: a missing asset or a failed copy warns, goes on and records nothing" {
    write_stock_app_service
    mock_command_script "pidof" "exit 1"
    local asset blocked says
    while IFS='|' read -r asset blocked says; do
        : > "$BATS_TEST_TMPDIR/log"
        [ "$asset" = absent ] || redirected_init_script > "$INSTALL_DIR/config/k2-webserver.init"
        [ "$blocked" = no ] || chmod 555 "$MOCK_ROOT/etc/init.d"
        run install_k2_webserver_backend k2
        chmod 755 "$MOCK_ROOT/etc/init.d"
        [ "$status" -eq 0 ] || fail "$says: status $status"
        grep -q "WARN.*$says" "$BATS_TEST_TMPDIR/log" || fail "$says: no warning"
        [ ! -f "$DISABLED_SERVICES_FILE" ] && [ ! -e "$MOCK_ROOT/etc/init.d/helix-k2-webserver" ] &&
            [ ! -e "$MOCK_ROOT/etc/rc.d/S99helix-k2-webserver" ] || fail "$says: left something behind"
    done <<'EOF'
absent|no|k2-webserver.init missing
present|yes|Could not install
EOF
}

# Install first so the hook's first platform_stop_competing_uis finds the
# script; start after because the service start's hook kills the live
# web-server. The installer runs set -eu, so both calls need their || guard.
@test "k2 install: main.sh installs before the service, starts after, and neither aborts" {
    awk '
        /install_k2_webserver_backend "\$platform"/ { if (!ins) ins = NR; want = "ok1" }
        /start_k2_webserver_backend "\$platform"/ { if (!str) str = NR; want = "ok2" }
        /start_service "\$platform"/ { if (!svc) svc = NR }
        want != "" && (/\|\|/ || /log_warn/) { seen[want] = 1 }
        want != "" && !/\\$/ { want = "" }
        END { exit !(ins && svc && str && ins < svc && svc < str && seen["ok1"] && seen["ok2"]) }
    ' "$MAIN_MODULE"
}

# rc.common's enable exits 0 when at least one link was made.
@test "k2 install: a half-made pair of boot links fails loudly" {
    write_fake_webserver
    write_stock_app_service
    write_shim_source
    redirected_init_script > "$INSTALL_DIR/config/k2-webserver.init"
    mock_command_script "pidof" "exit 1"
    cp "$MOCK_ROOT/etc/rc.common" "$BATS_TEST_TMPDIR/rc.common"

    local drop fn service missing
    while read -r drop fn service missing; do
        cp "$BATS_TEST_TMPDIR/rc.common" "$MOCK_ROOT/etc/rc.common"
        sed -i "\\|ln -sfn.*rc\\.d/$drop|d" "$MOCK_ROOT/etc/rc.common"
        : > "$BATS_TEST_TMPDIR/log"
        run "$fn" k2
        [ "$status" -ne 0 ] || fail "$fn without $missing: reported success"
        grep -q "ERROR.*$missing" "$BATS_TEST_TMPDIR/log" &&
            grep -q "Manual fix:.*init\.d/$service enable" "$BATS_TEST_TMPDIR/log" ||
            fail "$fn without $missing: $(cat "$BATS_TEST_TMPDIR/log")"
    done <<'EOF'
K install_k2_webserver_backend helix-k2-webserver K01helix-k2-webserver
S install_procd_shim_k2 helixscreen S99helixscreen
EOF
    # The ledger entry precedes the enable, and nothing is started.
    grep -qF "sysv-created:$MOCK_ROOT/etc/init.d/helix-k2-webserver" "$DISABLED_SERVICES_FILE"
    [ ! -f "$BATS_TEST_TMPDIR/servers.log" ]
}

@test "k2 shim install: a fresh install copies the shim, links both slots and drops a stale one" {
    write_shim_source
    ln -s ../init.d/helixscreen "$MOCK_ROOT/etc/rc.d/S50helixscreen"

    run install_procd_shim_k2
    [ "$status" -eq 0 ]
    cmp -s "$INSTALL_DIR/config/helixscreen-k2-procd-shim.sh" "$MOCK_ROOT/etc/init.d/helixscreen"
    [ -x "$MOCK_ROOT/etc/init.d/helixscreen" ]
    [ "$(readlink "$MOCK_ROOT/etc/rc.d/S99helixscreen")" = "../init.d/helixscreen" ]
    [ "$(readlink "$MOCK_ROOT/etc/rc.d/K01helixscreen")" = "../init.d/helixscreen" ]
    [ ! -e "$MOCK_ROOT/etc/rc.d/S50helixscreen" ]
}

# The shim lives on the root overlay, which can be full during a self-update.
# A copy that dies mid-write must never leave the boot entry truncated.
@test "k2 shim install: an identical shim is not copied; a failed copy never truncates one" {
    write_shim_source
    local dest="$MOCK_ROOT/etc/init.d/helixscreen"
    # ENOSPC: the destination is opened (truncated) and the write fails.
    cp() { echo "cp $*" >> "$BATS_TEST_TMPDIR/cp-calls"; : > "$2"; return 1; }

    run install_procd_shim_k2
    [ "$status" -ne 0 ]
    [ ! -e "$dest" ]

    printf '#!/bin/sh %s\nSTART=99\nSTOP=01\n# older shim\n' "$MOCK_ROOT/etc/rc.common" > "$dest"
    chmod +x "$dest"
    command cp "$dest" "$BATS_TEST_TMPDIR/before"
    run install_procd_shim_k2
    cmp -s "$BATS_TEST_TMPDIR/before" "$dest"
    grep -q "WARN.*kept" "$BATS_TEST_TMPDIR/log"
    [ -z "$(ls "$MOCK_ROOT/etc/init.d" | grep '\.new\.')" ]

    command cp "$INSTALL_DIR/config/helixscreen-k2-procd-shim.sh" "$dest"
    rm -f "$BATS_TEST_TMPDIR/cp-calls"
    run install_procd_shim_k2
    [ "$status" -eq 0 ]
    [ ! -e "$BATS_TEST_TMPDIR/cp-calls" ]
    [ "$(readlink "$MOCK_ROOT/etc/rc.d/S99helixscreen")" = "../init.d/helixscreen" ]
}

@test "k2 shim install: a verification failure warns instead of aborting the install" {
    awk '$0 ~ /install_procd_shim_k2 \|\|/ { ok = 1 } END { exit !ok }' "$MODULE"
}

# The shim installed with its boot links already made, the fake rc.common's
# enable recording each call, and the links' mtimes pinned so a remove and
# recreate shows up.
shim_with_current_links() {
    write_shim_source
    cp "$INSTALL_DIR/config/helixscreen-k2-procd-shim.sh" "$MOCK_ROOT/etc/init.d/helixscreen"
    chmod +x "$MOCK_ROOT/etc/init.d/helixscreen"
    ln -s ../init.d/helixscreen "$MOCK_ROOT/etc/rc.d/S99helixscreen"
    ln -s ../init.d/helixscreen "$MOCK_ROOT/etc/rc.d/K01helixscreen"
    touch -h -d @978307200 "$MOCK_ROOT/etc/rc.d/S99helixscreen" "$MOCK_ROOT/etc/rc.d/K01helixscreen"
    sed -i "/^    enable)/a\\        echo enable >> \"$BATS_TEST_TMPDIR/enable-calls\"" "$MOCK_ROOT/etc/rc.common"
}

link_mtime() { stat -c %Y "$MOCK_ROOT/etc/rc.d/$1"; }

# On a full or read-only overlay the unlink can succeed while enable cannot
# recreate the links, so links that already verify are left untouched.
@test "k2 rc.d helper: right links are left alone; stale, missing or foreign ones are remade" {
    shim_with_current_links
    local rcd="$MOCK_ROOT/etc/rc.d" break
    run enable_and_verify_rcd "$MOCK_ROOT/etc/init.d/helixscreen"
    [ "$status" -eq 0 ]
    [ ! -e "$BATS_TEST_TMPDIR/enable-calls" ]
    [ "$(link_mtime S99helixscreen)" = "978307200" ]
    [ "$(link_mtime K01helixscreen)" = "978307200" ]
    grep -q "INFO.*already current" "$BATS_TEST_TMPDIR/log"

    for break in "ln -s ../init.d/helixscreen $rcd/S80helixscreen" \
        "rm $rcd/K01helixscreen" \
        "ln -sfn ../init.d/other $rcd/S99helixscreen"; do
        rm -f "$BATS_TEST_TMPDIR/enable-calls"
        $break
        run enable_and_verify_rcd "$MOCK_ROOT/etc/init.d/helixscreen"
        [ "$status" -eq 0 ] && [ -s "$BATS_TEST_TMPDIR/enable-calls" ] && [ ! -e "$rcd/S80helixscreen" ] &&
            [ "$(readlink "$rcd/S99helixscreen")" = "../init.d/helixscreen" ] &&
            [ "$(readlink "$rcd/K01helixscreen")" = "../init.d/helixscreen" ] || fail "not remade after: $break"
    done
}

@test "k2 hook: a service start takes the stock set down and leaves web-server serving" {
    write_fake_webserver
    write_stock_app_service
    "$MOCK_ROOT/etc/init.d/app" enable
    redirected_init_script > "$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    chmod +x "$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    seed_app_tracks_webserver
    mock_pidof_webserver
    mock_command_script "killall" "echo \"\$*\" >> '$BATS_TEST_TMPDIR/killed'"

    # Serving before the service start, as after a previous boot.
    "$MOCK_ROOT/etc/init.d/helix-k2-webserver" start
    await_launch_count 1
    local pid
    pid="$(cat "$MOCK_ROOT/var/run/procd-helix-k2-webserver.pid")"
    kill -0 "$pid"

    # The hook's app stop kills the instance procd tracked.
    run_hook_stop_competing_uis

    # A new procd record, not a bare launch: the restore went through the
    # init script.
    local newpid
    newpid="$(cat "$MOCK_ROOT/var/run/procd-helix-k2-webserver.pid" 2>/dev/null)"
    [ "$newpid" != "$pid" ]
    kill -0 "$newpid"
    await_launch_count 2
    # The display stack and AI daemons go, web-server is spared, and the stock
    # app stays disabled at boot.
    [ "$(tr '\n' ' ' < "$BATS_TEST_TMPDIR/killed")" = \
        "display-server Monitor master-server audio-server wifi-server app-server upgrade-server boot-play " ]
    [ ! -e "$MOCK_ROOT/etc/rc.d/S99app" ]

    kill "$newpid" 2>/dev/null || true
}

@test "k2 hook: guarded direct launch when the init script is absent" {
    # An older deploy without /etc/init.d/helix-k2-webserver must still
    # come back serving after the app stop.
    write_fake_webserver
    write_stock_app_service
    seed_app_tracks_webserver
    mock_pidof_webserver
    mock_command_script "killall" 'exit 0'

    # The carve-out's previous instance, tracked under the app service so
    # its stop kills it exactly as the stock killall would.
    "$MOCK_ROOT/usr/bin/web-server" >/dev/null 2>&1 &
    local pid=$!
    echo "$pid" > "$MOCK_ROOT/var/run/procd-helix-k2-webserver.pid"
    kill -0 "$pid"
    await_launch_count 1

    run_hook_stop_competing_uis

    await_launch_count 2
    local newpid
    newpid="$(cat "$BATS_TEST_TMPDIR/webserver.pid")"
    kill -0 "$newpid"

    kill "$newpid" 2>/dev/null || true
}

@test "k2 hook: a live web-server is left alone by the restore guards" {
    # With the stock app service absent, nothing kills the serving
    # instance; the restore's start sees web-server alive and registers
    # nothing, so exactly the original instance keeps serving.
    write_fake_webserver
    redirected_init_script > "$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    chmod +x "$MOCK_ROOT/etc/init.d/helix-k2-webserver"
    mock_pidof_webserver
    mock_command_script "killall" 'exit 0'

    "$MOCK_ROOT/etc/init.d/helix-k2-webserver" start
    local pid
    pid="$(cat "$MOCK_ROOT/var/run/procd-helix-k2-webserver.pid")"
    kill -0 "$pid"

    run_hook_stop_competing_uis

    await_launch_count 1
    [ "$(cat "$MOCK_ROOT/var/run/procd-helix-k2-webserver.pid")" = "$pid" ]
    kill -0 "$pid"

    kill "$pid" 2>/dev/null || true
}
