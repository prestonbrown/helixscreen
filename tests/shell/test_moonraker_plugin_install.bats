#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

load helpers

setup() {
    skip_line_tracking
    # A restart that never completes waits this many one-second rounds.
    export HELIX_MOONRAKER_UP_SECS=5
}

REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"

# Overridable so each guard can be proven to FIRE against a hand-broken copy
# of the script instead of the shipped one.
SCRIPT="${HELIX_PLUGIN_INSTALL_SH:-$REPO_ROOT/moonraker-plugin/install.sh}"
PLUGIN_PY="${HELIX_PLUGIN_PRINT_PY:-$REPO_ROOT/moonraker-plugin/helix_print.py}"
STRIP_PY="${HELIX_STRIP_PY:-$REPO_ROOT/moonraker-plugin/strip_phase_tracking.py}"

write_instrumented_printer_cfg() {
    cat > "$1" <<'EOF'
[include helix_macros.cfg]

[printer]
kinematics: corexy

[gcode_macro PRINT_START]
description: Start print
gcode:
    {% set BED_TEMP = params.BED_TEMP|default(60)|float %}
    {% set EXTRUDER_TEMP = params.EXTRUDER_TEMP|default(200)|float %}
    M190 S{BED_TEMP}
    # <<< HELIX_TRACKING v2 >>>
    HELIX_PHASE_HEATING_BED
    # <<< /HELIX_TRACKING >>>
    G28
    # <<< HELIX_TRACKING v2 >>>
    HELIX_PHASE_HOMING
    # <<< /HELIX_TRACKING >>>

    QUAD_GANTRY_LEVEL
    # <<< HELIX_TRACKING v2 >>>
    HELIX_PHASE_QGL
    # <<< /HELIX_TRACKING >>>
    BED_MESH_CALIBRATE ADAPTIVE=1
    # <<< HELIX_TRACKING v2 >>>
    HELIX_PHASE_BED_MESH
    # <<< /HELIX_TRACKING >>>
    M109 S{EXTRUDER_TEMP}
    # <<< HELIX_TRACKING v2 >>>
    HELIX_PHASE_HEATING_NOZZLE
    # <<< /HELIX_TRACKING >>>
    CLEAN_NOZZLE
    # <<< HELIX_TRACKING v2 >>>
    HELIX_PHASE_CLEANING
    # <<< /HELIX_TRACKING >>>
    PURGE_LINE   ; prime
    # <<< HELIX_TRACKING v2 >>>
    HELIX_PHASE_PURGING
    # <<< /HELIX_TRACKING >>>

    # <<< HELIX_TRACKING v2 >>>
    HELIX_READY
    # <<< /HELIX_TRACKING >>>
[extruder]
step_pin: PA1

[heater_bed]
heater_pin: PB1
EOF
}

# The same macro, before instrumentation - what a correct strip must produce.
write_original_printer_cfg() {
    cat > "$1" <<'EOF'
[include helix_macros.cfg]

[printer]
kinematics: corexy

[gcode_macro PRINT_START]
description: Start print
gcode:
    {% set BED_TEMP = params.BED_TEMP|default(60)|float %}
    {% set EXTRUDER_TEMP = params.EXTRUDER_TEMP|default(200)|float %}
    M190 S{BED_TEMP}
    G28

    QUAD_GANTRY_LEVEL
    BED_MESH_CALIBRATE ADAPTIVE=1
    M109 S{EXTRUDER_TEMP}
    CLEAN_NOZZLE
    PURGE_LINE   ; prime

[extruder]
step_pin: PA1

[heater_bed]
heater_pin: PB1
EOF
}

# curl proper (its --version starts "curl <digit>"), exiting $1 for every other
# call and logging its argv to $2 when given. Asked for the status (-w), it
# reports an empty 200 when it exits 0 and no answer otherwise.
mock_real_curl() {
    local status="$1" log="${2:-}"
    local body='case "$1" in --version) echo "curl 8.5.0 (x86_64-pc-linux-gnu)"; exit 0;; esac'
    if [ -n "$log" ]; then
        body="$body
printf '%s\\n' \"\$*\" >> '$log'"
    fi
    local code=000
    [ "$status" -ne 0 ] || code=200
    mock_command_script "curl" "$body
case \" \$* \" in *' -w '*) printf '\\n%s' $code ;; esac
exit $status"
}

setup_instrumented_home() {
    local home="$1"
    mock_fake_clock
    mkdir -p "$home/moonraker/moonraker/components" "$home/printer_data/config" "$home/plugin"
    : > "$home/plugin/helix_print.py"
    ln -s "$home/plugin/helix_print.py" "$home/moonraker/moonraker/components/helix_print.py"

    local c="$home/printer_data/config"
    cp "$REPO_ROOT/assets/config/helix_macros.cfg" "$c/helix_macros.cfg"
    printf '[server]\nhost: 0.0.0.0\n\n[helix_print]\n# HelixScreen plugin - auto-configured\n\n[octoprint_compat]\n' \
        > "$c/moonraker.conf"
    write_instrumented_printer_cfg "$c/printer.cfg"

    for cmd in sudo service; do
        mock_command_script "$cmd" 'exit 0'
    done
    mock_real_curl 0
    mock_command_script "wget" 'exit 8'
}

link_tools() {
    local bin="$1" tool p
    shift
    for tool; do
        p="$(command -v "$tool")" && ln -sf "$p" "$bin/$tool"
    done
}

path_without_python3() {
    local bin="$BATS_TEST_TMPDIR/no-python3-path" p
    mkdir -p "$bin"
    link_tools "$bin" sh dirname basename cp mv rm ln grep awk sed tail tr cat date sleep readlink
    for p in "$BATS_TEST_TMPDIR"/bin/*; do
        [ -e "$p" ] && ln -sf "$p" "$bin/${p##*/}"
    done
    printf '%s' "$bin"
}

# HelixScreen runs install.sh from a NoNewPrivileges service, where sudo can
# never work; it passes --no-restart and restarts Moonraker over its API.
@test "--no-restart leaves Moonraker alone on both auto paths" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_instrumented_home "$home"
    local log="$BATS_TEST_TMPDIR/sudo.log"
    mock_command_script "sudo" "echo \"\$*\" >> '$log'"
    mock_command_script "service" "echo \"service \$*\" >> '$log'"

    run env HOME="$home" sh "$SCRIPT" --no-restart --uninstall-auto
    [ "$status" -eq 0 ]
    [ ! -e "$log" ] || fail "uninstall restarted Moonraker: $(cat "$log")"

    run env HOME="$home" sh "$SCRIPT" --no-restart --auto
    [ "$status" -eq 0 ]
    [ ! -e "$log" ] || fail "install restarted Moonraker: $(cat "$log")"
    grep -q '^\[helix_print\]' "$home/printer_data/config/moonraker.conf"
}

@test "auto and interactive uninstall strip PRINT_START, keep helix_macros.cfg and remove the plugin" {
    local mode home="$BATS_TEST_TMPDIR/home" expected="$BATS_TEST_TMPDIR/expected_printer.cfg" kept
    write_original_printer_cfg "$expected"
    # Only the auto path edits moonraker.conf; the interactive one prints a reminder.
    while IFS='|' read -r mode kept; do
        rm -rf "$home"
        setup_instrumented_home "$home"
        local c="$home/printer_data/config"
        run env HOME="$home" sh "$SCRIPT" "$mode"
        [ "$status" -eq 0 ] || fail "row: $mode: exit $status: $output"
        diff "$expected" "$c/printer.cfg" || fail "row: $mode: printer.cfg"
        cmp -s "$REPO_ROOT/assets/config/helix_macros.cfg" "$c/helix_macros.cfg" \
            || fail "row: $mode: helix_macros.cfg was modified"
        [ ! -e "$home/moonraker/moonraker/components/helix_print.py" ] || fail "row: $mode: plugin left"
        [ "$(grep -c '^\[helix_print\]' "$c/moonraker.conf")" = "$kept" ] || fail "row: $mode: section"
    done <<'ROWS'
--uninstall-auto|0
--uninstall|1
ROWS
}

@test "auto_uninstall warns and continues when python3 is unavailable" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_instrumented_home "$home"
    local before="$BATS_TEST_TMPDIR/before_printer.cfg"
    cp "$home/printer_data/config/printer.cfg" "$before"

    local no_py3
    no_py3=$(path_without_python3)

    run env HOME="$home" PATH="$no_py3:$HELIX_TEST_SANDBOX_BIN" sh "$SCRIPT" --uninstall-auto
    # PRINT_START could not be checked at all, so this is "needs attention"
    # (2), not full success - the plugin itself is still gone.
    [ "$status" -eq 2 ]
    contains "python3 not found" "$output"

    # Nothing about PRINT_START was touched; only the symlink and
    # moonraker.conf section, which do not need python3, were removed.
    cmp -s "$before" "$home/printer_data/config/printer.cfg" \
        || fail "printer.cfg changed with no python3 available"
}

@test "uninstall reports needs-attention when PRINT_START has an anomaly" {
    local mode home="$BATS_TEST_TMPDIR/home" before="$BATS_TEST_TMPDIR/before_printer.cfg"
    for mode in --uninstall-auto --uninstall; do
        echo "row: $mode"
        rm -rf "$home"
        setup_instrumented_home "$home"
        local c="$home/printer_data/config"
        # An unmatched BEGIN marker: the strip skips the file, which is not clean either.
        printf '[gcode_macro PRINT_START]\ngcode:\n    G28\n    # <<< HELIX_TRACKING v2 >>>\n    HELIX_PHASE_HOMING\n' \
            > "$c/printer.cfg"
        cp "$c/printer.cfg" "$before"
        run env HOME="$home" sh "$SCRIPT" "$mode"
        [ "$status" -eq 2 ] || fail "row: $mode: exit $status: $output"
        contains "next step" "$output"
        [ ! -e "$home/moonraker/moonraker/components/helix_print.py" ] || fail "row: $mode: plugin left"
        cmp -s "$before" "$c/printer.cfg" || fail "row: $mode: the anomalous file was modified"
    done
}

@test "uninstall reports needs-attention when the strip cannot write a file" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    local mode home="$BATS_TEST_TMPDIR/home"
    for mode in --uninstall-auto --uninstall; do
        echo "row: $mode"
        rm -rf "$home"
        setup_instrumented_home "$home"
        local c="$home/printer_data/config"
        # Only this subdirectory is read-only, so printer.cfg and moonraker.conf stay editable.
        mkdir -p "$c/macros"
        write_instrumented_printer_cfg "$c/macros/print_start.cfg"
        chmod 0555 "$c/macros"
        run env HOME="$home" sh "$SCRIPT" "$mode"
        chmod 0755 "$c/macros"
        [ "$status" -eq 2 ] || fail "row: $mode: exit $status: $output"
        contains "failed to strip" "$output"
        [ ! -e "$home/moonraker/moonraker/components/helix_print.py" ] || fail "row: $mode: plugin left"
    done
}

@test "auto_uninstall keeps its outcome when Moonraker does not answer" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_instrumented_home "$home"
    mock_real_curl 7
    run env HOME="$home" sh "$SCRIPT" --uninstall-auto
    [ "$status" -eq 0 ] || fail "want 0, got $status: $output"
    contains "Moonraker is not running" "$output"
    [ ! -e "$home/moonraker/moonraker/components/helix_print.py" ]
}

@test "auto_uninstall reports needs-attention when moonraker.conf cannot be backed up" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    local home="$BATS_TEST_TMPDIR/home"
    setup_instrumented_home "$home"
    local c="$home/printer_data/config"
    # A clean (non-instrumented) printer.cfg so the phase-tracking strip has
    # nothing to write and exits 0 on its own - isolating this test to the
    # moonraker.conf backup/edit step.
    write_original_printer_cfg "$c/printer.cfg"
    chmod 0555 "$c"

    run env HOME="$home" sh "$SCRIPT" --uninstall-auto
    chmod 0755 "$c"  # restore so bats can clean up the tmpdir

    [ "$status" -eq 2 ]
    contains "Could not back up moonraker.conf" "$output"
    [ ! -e "$home/moonraker/moonraker/components/helix_print.py" ]
}

# A Creality K1-series box: HOME is /root with no Moonraker in it, the Moonraker
# repo is nested inside /usr/data/moonraker, and printer_data is under
# /usr/data. Only the running process says where any of it is.
setup_creality_k1_layout() {
    local root="$1"
    local pkg="$root/usr/data/moonraker/moonraker/moonraker"
    local data="$root/usr/data/printer_data"
    mkdir -p "$pkg/components" "$data/config" "$root/home" "$root/proc/1444"
    : > "$pkg/moonraker.py"
    printf '[server]\nhost: 0.0.0.0\n' > "$data/config/moonraker.conf"
    printf '%s\0' "$root/usr/data/moonraker/moonraker-env/bin/python" "$pkg/moonraker.py" \
        -d "$data" > "$root/proc/1444/cmdline"
    for cmd in sudo service; do
        mock_command_script "$cmd" 'exit 0'
    done
    mock_real_curl 0
    mock_command_script "wget" 'exit 8'
}

@test "auto install and uninstall find a Creality K1 Moonraker from its running process, through latest" {
    local root="$BATS_TEST_TMPDIR/k1"
    setup_creality_k1_layout "$root"
    local link="$root/usr/data/moonraker/moonraker/moonraker/components/helix_print.py"
    # A link through a package's latest link survives the package's upgrades (#2136).
    local apps="$root/oem/apps/helixscreen"
    mkdir -p "$apps/helixscreen-1.1.0/moonraker-plugin"
    cp "$REPO_ROOT"/moonraker-plugin/*.sh "$REPO_ROOT"/moonraker-plugin/*.py \
        "$apps/helixscreen-1.1.0/moonraker-plugin/"
    ln -s helixscreen-1.1.0 "$apps/latest"

    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" \
        sh "$apps/latest/moonraker-plugin/install.sh" --no-restart --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    [ "$(readlink "$link")" = "$apps/latest/moonraker-plugin/helix_print.py" ] \
        || fail "link names $(readlink "$link"), not the path through latest"
    grep -q '^\[helix_print\]' "$root/usr/data/printer_data/config/moonraker.conf"
    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" sh "$SCRIPT" --no-restart --uninstall-auto
    [ "$status" -eq 0 ] || fail "uninstall failed: $output"
    [ ! -e "$link" ] && [ ! -L "$link" ]
}

@test "plugin installer searches every Moonraker root the main installer knows" {
    local roots
    roots=$(sed -n '/^MOONRAKER_SRC_PATHS="/,/^"/p' "$REPO_ROOT/scripts/lib/installer/moonraker.sh" | grep '^/')
    [ -n "$roots" ] || fail "no roots parsed from scripts/lib/installer/moonraker.sh"
    local plugin_roots
    plugin_roots=$(sed -n '/^MOONRAKER_SRC_PATHS="/,/^"/p' "$SCRIPT" | grep '^/')
    local r
    for r in $roots; do
        printf '%s\n' "$plugin_roots" | grep -qx "$r" || fail "plugin install.sh misses Moonraker root $r"
    done
}

setup_forgex_layout() {
    local root="$1"
    local chroot="$root/data/.mod/.forge-x"
    local pkg="$chroot/root/moonraker-env/moonraker"
    local cfg="$chroot/root/printer_data/config"
    mkdir -p "$pkg/components" "$cfg/mod" "$cfg/mod_data" "$root/home" "$root/proc/1925"
    : > "$pkg/moonraker.py"
    printf '[server]\nport: 7125\n\n[include mod_data/user.moonraker.conf]\n' > "$cfg/mod/moonraker.conf"
    ln -s mod/moonraker.conf "$cfg/moonraker.conf"
    printf '[authorization]\ntrusted_clients:\n  0.0.0.0/0\n' > "$cfg/mod_data/user.moonraker.conf"
    printf '%s\0' /root/moonraker-env/bin/python3 /root/moonraker-env/moonraker/moonraker.py \
        -d /root/printer_data > "$root/proc/1925/cmdline"
    ln -s "$chroot" "$root/proc/1925/root"
    # The plugin as installed under the bind-mounted /opt/config.
    mkdir -p "$chroot/opt/config/mod_data/helixscreen"
    cp -R "$REPO_ROOT/moonraker-plugin" "$chroot/opt/config/mod_data/helixscreen/"
    for cmd in sudo service; do
        mock_command_script "$cmd" 'exit 0'
    done
    mock_real_curl 0
    mock_command_script "wget" 'exit 8'
}

FORGEX_PLUGIN=/opt/config/mod_data/helixscreen/moonraker-plugin

@test "auto install and uninstall from outside a Forge-X chroot restore the user conf byte for byte" {
    local root="$BATS_TEST_TMPDIR/fx"
    setup_forgex_layout "$root"
    local chroot="$root/data/.mod/.forge-x"
    local cfg="$chroot/root/printer_data/config" conf
    local link="$chroot/root/moonraker-env/moonraker/components/helix_print.py"
    conf=$(user_conf_of "$root")
    cp "$conf" "$BATS_TEST_TMPDIR/conf.before"
    cp "$cfg/mod/moonraker.conf" "$BATS_TEST_TMPDIR/mod.conf.before"

    forgex_install "$root"
    [ -L "$link" ] || fail "no plugin link in the chroot's components"
    [ "$(readlink "$link")" = "$FORGEX_PLUGIN/helix_print.py" ] \
        || fail "link names $(readlink "$link"), not the in-chroot path"
    grep -q '^\[helix_print\]' "$conf" || fail "section not in user.moonraker.conf"

    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" \
        sh "$chroot$FORGEX_PLUGIN/install.sh" --no-restart --uninstall-auto
    [ "$status" -eq 0 ] || fail "uninstall failed: $output"
    [ ! -L "$link" ]
    cmp "$BATS_TEST_TMPDIR/conf.before" "$conf" \
        || fail "user conf drifted: $(diff "$BATS_TEST_TMPDIR/conf.before" "$conf")"
    [ -L "$cfg/moonraker.conf" ] || fail "the mod's moonraker.conf symlink was replaced"
    cmp -s "$BATS_TEST_TMPDIR/mod.conf.before" "$cfg/mod/moonraker.conf" \
        || fail "the mod's own moonraker.conf was edited"
}

@test "auto install refuses a plugin Moonraker cannot see from its chroot" {
    local root="$BATS_TEST_TMPDIR/fx"
    setup_forgex_layout "$root"
    local chroot="$root/data/.mod/.forge-x"

    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" sh "$SCRIPT" --no-restart --auto
    [ "$status" -ne 0 ] || fail "installed a link Moonraker cannot follow"
    contains "cannot see" "$output"
    [ ! -e "$chroot/root/moonraker-env/moonraker/components/helix_print.py" ] \
        && [ ! -L "$chroot/root/moonraker-env/moonraker/components/helix_print.py" ]
}

# A chroot(8) that logs its argv to $1, checks the program it was handed
# exists inside the root, and runs it as the host's real python3 with every
# absolute argument re-rooted, exiting $2 instead when given.
mock_chroot() {
    local log="$1" status="${2:-}" py
    py=$(command -v python3)
    local body="printf '%s\\n' \"\$*\" >> '$log'"
    if [ -n "$status" ]; then
        body="$body
exit $status"
    else
        body="$body
root=\$1; prog=\$2; shift 2
[ -x \"\$root\$prog\" ] || { echo \"chroot: \$prog: not found\" >&2; exit 127; }
for a; do case \$a in /*) a=\$root\$a ;; esac; set -- \"\$@\" \"\$a\"; shift; done
exec '$py' \"\$@\""
    fi
    mock_command_script "chroot" "$body"
}

# The Forge-X layout with an instrumented PRINT_START and a python3 inside the
# chroot, which is all the python3 an AD5X has.
setup_forgex_instrumented() {
    local chroot="$1/data/.mod/.forge-x"
    setup_forgex_layout "$1"
    write_instrumented_printer_cfg "$chroot/root/printer_data/config/printer.cfg"
    mkdir -p "$chroot/usr/bin"
    : > "$chroot/usr/bin/python3"
    chmod +x "$chroot/usr/bin/python3"
}

@test "on Forge-X with no python3 outside the chroot, auto uninstall strips PRINT_START with the chroot's" {
    local root="$BATS_TEST_TMPDIR/fx"
    setup_forgex_instrumented "$root"
    local chroot="$root/data/.mod/.forge-x" log="$BATS_TEST_TMPDIR/chroot.log"
    mock_chroot "$log"
    write_original_printer_cfg "$BATS_TEST_TMPDIR/expected_printer.cfg"

    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" PATH="$(path_without_python3):$HELIX_TEST_SANDBOX_BIN" \
        sh "$chroot$FORGEX_PLUGIN/install.sh" --no-restart --uninstall-auto
    [ "$status" -eq 0 ] || fail "uninstall reported $status: $output"
    [ "$(sed -n 1p "$log")" = "$chroot /usr/bin/python3 $FORGEX_PLUGIN/strip_phase_tracking.py /root/printer_data/config" ] \
        || fail "first chroot call: $(sed -n 1p "$log")"
    case "$(sed -n 2p "$log")" in
        "$chroot /usr/bin/python3 -c"*) ;;
        *) fail "second chroot call: $(sed -n 2p "$log")" ;;
    esac
    contains "uninstall_mesh_include" "$(cat "$log")"
    contains "$FORGEX_PLUGIN /root/printer_data/config" "$(cat "$log")"
    diff "$BATS_TEST_TMPDIR/expected_printer.cfg" "$chroot/root/printer_data/config/printer.cfg"
}

@test "on Forge-X, a strip that cannot run or fails in the chroot reaches the uninstall's status" {
    local name script root="$BATS_TEST_TMPDIR/fx" log="$BATS_TEST_TMPDIR/chroot.log"
    for name in "no python3 in the chroot" "script the chroot cannot see" "chroot strip fails"; do
        rm -rf "$root" "$log"
        setup_forgex_instrumented "$root"
        local chroot="$root/data/.mod/.forge-x"
        script="$chroot$FORGEX_PLUGIN/install.sh"
        [ "$name" != "no python3 in the chroot" ] || rm "$chroot/usr/bin/python3"
        [ "$name" != "script the chroot cannot see" ] || script="$SCRIPT"
        if [ "$name" = "chroot strip fails" ]; then mock_chroot "$log" 1; else mock_chroot "$log"; fi
        run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" PATH="$(path_without_python3):$HELIX_TEST_SANDBOX_BIN" \
            sh "$script" --no-restart --uninstall-auto
        [ "$status" -eq 2 ] || fail "row: $name: exit $status: $output"
        if [ "$name" = "chroot strip fails" ]; then
            contains "Phase-tracking strip reported a failure" "$output"
            contains "Could not remove the power-loss mesh include from printer.cfg" "$output"
        else
            contains "python3 not found" "$output"
            [ ! -e "$log" ] || fail "row: $name: chroot ran: $(cat "$log")"
        fi
    done
}

@test "with only wget, as outside Forge-X's chroot, the auto install restarts and waits" {
    local root="$BATS_TEST_TMPDIR/fx"
    setup_forgex_layout "$root"
    local chroot="$root/data/.mod/.forge-x"
    local log="$BATS_TEST_TMPDIR/wget.log" posted="$BATS_TEST_TMPDIR/posted"
    # The plugin is not loaded until Moonraker has been asked to restart.
    mock_command_script "wget" "printf '%s\\n' \"\$*\" >> '$log'
case \"\$*\" in *post-data*) : > '$posted' ;; esac
case \"\$*\" in *helix/status*)
    if [ -e '$posted' ]; then printf '{\"result\":{\"version\":\"$(bundled_version)\"}}'
    else echo 'ERROR 404: Not Found.' >&2; exit 8; fi ;;
esac
exit 0"
    mock_command_script "systemctl" 'exit 1'

    local bin="$BATS_TEST_TMPDIR/wget-only-path"
    mkdir -p "$bin"
    local tool
    link_tools "$bin" sh dirname basename cp mv rm ln grep awk sed tail tr cat date sleep readlink
    ln -sf "$BATS_TEST_TMPDIR/bin/wget" "$bin/wget"
    ln -sf "$BATS_TEST_TMPDIR/bin/systemctl" "$bin/systemctl"

    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" PATH="$bin:$HELIX_TEST_SANDBOX_BIN" \
        sh "$chroot$FORGEX_PLUGIN/install.sh" --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    grep -q -- "--post-data= http://127.0.0.1:7125/server/restart" "$log" \
        || fail "no self-restart request: $(cat "$log")"
    grep -q "http://127.0.0.1:7125/server/info" "$log" || fail "never waited for Moonraker"
    contains "Moonraker is ready" "$output"
}

add_running_klipper() {
    local root="$1" mode="$2"
    local extras="$root/opt/klipper/klippy/extras"
    mkdir -p "$extras" "$root/proc/1820"
    : > "$root/opt/klipper/klippy/klippy.py"
    {
        printf '            for root, dirs, files in os.walk(\n'
        printf '                    self.sdcard_dirname, followlinks=True, topdown=True):\n'
        case "$mode" in
            hides)
                printf '                # Ignore hidden files and directories\n'
                printf "                files = [f for f in files if not f[0] == '.']\n"
                printf "                dirs[:] = [d for d in dirs if not d[0] == '.']\n"
                ;;
            hides-startswith)
                printf "                dirs[:] = [d for d in dirs if not d.startswith('.')]\n"
                ;;
        esac
        printf '                for name in files:\n'
    } > "$extras/virtual_sdcard.py"
    printf '%s\0' /opt/Python-3.7.11/bin/python3.7 "$root/opt/klipper/klippy/klippy.py" \
        /opt/config/printer.cfg > "$root/proc/1820/cmdline"
}

forgex_install() {
    local root="$1"
    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" \
        sh "$root/data/.mod/.forge-x$FORGEX_PLUGIN/install.sh" --no-restart --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
}

user_conf_of() {
    printf '%s' "$1/data/.mod/.forge-x/root/printer_data/config/mod_data/user.moonraker.conf"
}

@test "with no curl and no wget, as on a Creality K2, the auto install restarts and waits through python3" {
    local home="$BATS_TEST_TMPDIR/home" log="$BATS_TEST_TMPDIR/python.log"
    setup_plain_home "$home"
    mkdir -p "$BATS_TEST_TMPDIR/run"
    # urllib's import probe passes; a request logs its method and URL and
    # answers, with the body /server/info would carry.
    mock_command_script "python3" "[ \"\$2\" = -c ] && exit 0
cat > /dev/null
printf '%s %s %s\\n' \"\$HELIX_HTTP_METHOD\" \"\$HELIX_HTTP_URL\" \"\$HELIX_HTTP_TIMEOUT\" >> '$log'
[ \"\$HELIX_HTTP_METHOD\" != POST ] || : > '$BATS_TEST_TMPDIR/posted'
case \"\$HELIX_HTTP_URL\" in
    *server/info*) printf '200\\n%s' '{\"result\":{\"components\":[]}}' ;;
    *helix/status*)
        if [ -e '$BATS_TEST_TMPDIR/posted' ]; then printf '200\\n%s' '{\"result\":{\"version\":\"$(bundled_version)\"}}'
        else printf '404\\n'; fi ;;
    *) printf '200\\n' ;;
esac
exit 0"
    mock_fake_clock

    local bin="$BATS_TEST_TMPDIR/k2-path"
    mkdir -p "$bin"
    local tool
    link_tools "$bin" sh dirname basename cp mv rm ln grep awk sed tail tr cat date readlink id find mkdir chmod head
    for tool in python3 sleep sudo service; do
        ln -sf "$BATS_TEST_TMPDIR/bin/$tool" "$bin/$tool"
    done

    run env HOME="$home" PATH="$bin:$HELIX_TEST_SANDBOX_BIN" \
        sh "$SCRIPT" --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    grep -q '^POST http://127.0.0.1:7125/server/restart ' "$log" || fail "no self-restart request: $(cat "$log" 2>/dev/null)"
    grep -q '^GET http://127.0.0.1:7125/server/info ' "$log" || fail "never asked Moonraker: $(cat "$log" 2>/dev/null)"
    contains "Moonraker is ready" "$output"
    if printf '%s' "$output" | grep -q 'did not respond'; then fail "waited out a Moonraker that answers: $output"; fi
}

@test "python_http and its probe never import a module from the current directory" {
    command -v python3 >/dev/null 2>&1 || skip "no python3"
    local d="$BATS_TEST_TMPDIR/cwd" marker="$BATS_TEST_TMPDIR/shadowed"
    mkdir -p "$d"
    printf "open('%s', 'w').close()\n" "$marker" > "$d/urllib.py"

    run sh -c 'cd "$2" && . "$1" && python_http GET http://127.0.0.1:9/ 1' sh \
        "$REPO_ROOT/moonraker-plugin/helix_print_conf.sh" "$d"
    [ ! -e "$marker" ] || fail "imported the urllib.py in the current directory"
}

# A Klipper that skips dot-directories cannot print from a hidden symlink_dir.
@test "symlink_dir follows what the running Klipper can see, and a user value is kept" {
    local name klipper want root="$BATS_TEST_TMPDIR/fx" conf
    while IFS='|' read -r name klipper want; do
        echo "row: $name"
        rm -rf "$root"
        setup_forgex_layout "$root"
        [ -z "$klipper" ] || add_running_klipper "$root" "$klipper"
        conf=$(user_conf_of "$root")
        [ "$name" != "user value" ] || printf '\n[helix_print]\nsymlink_dir: my_links\ncleanup_delay: 600\n' >> "$conf"
        forgex_install "$root"
        [ "$name" != "user value" ] || contains "Keeping the symlink_dir" "$output"
        forgex_install "$root"
        local got
        got=$(awk '/^symlink_dir:/ { print $2 }' "$conf" | tr '\n' ' ')
        [ "$got" = "$want" ] || fail "row: $name: symlink_dir '$got', want '$want'"
    done <<'ROWS'
hides dot-directories|hides|helix_print 
prunes with startswith|hides-startswith|helix_print 
lists dot-directories|lists|
no Klipper running||
user value|hides|my_links 
ROWS
}

# A Pi-style HOME with a Moonraker checkout and a moonraker.conf that has no
# [helix_print] yet, the restart path shimmed as in setup_instrumented_home.
setup_plain_home() {
    local home="$1"
    mkdir -p "$home/moonraker/moonraker/components" "$home/printer_data/config"
    printf '[server]\nhost: 0.0.0.0\n' > "$home/printer_data/config/moonraker.conf"
    for cmd in sudo service; do
        mock_command_script "$cmd" 'exit 0'
    done
    mock_real_curl 0
    mock_command_script "wget" 'exit 8'
    mock_fake_clock
}

# Every [helix_print] header under config dir $1, across all its files but
# the backups an edit leaves.
count_helix_sections() {
    find "$1" -type f ! -name '*.bak.*' -exec grep -h '^\[helix_print\]' {} + | wc -l | tr -d ' '
}

@test "a [helix_print] in an included file is the only one, and uninstall removes it" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_plain_home "$home"
    local c="$home/printer_data/config"
    printf '[server]\nhost: 0.0.0.0\n\n[include helix.conf]\n' > "$c/moonraker.conf"
    printf '[helix_print]\nenabled: True\n\n[octoprint_compat]\n' > "$c/helix.conf"
    cp "$c/moonraker.conf" "$BATS_TEST_TMPDIR/conf.before"

    run env HOME="$home" sh "$SCRIPT" --no-restart --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    [ "$(count_helix_sections "$c")" -eq 1 ] || fail "duplicate [helix_print]"
    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$c/moonraker.conf" || fail "moonraker.conf was edited"
    [ -L "$home/moonraker/moonraker/components/helix_print.py" ]

    run env HOME="$home" sh "$SCRIPT" --no-restart --uninstall-auto
    [ "$status" -eq 0 ] || fail "uninstall failed: $output"
    [ "$(count_helix_sections "$c")" -eq 0 ] || fail "[helix_print] survived: $(cat "$c/helix.conf")"
    grep -q '^\[octoprint_compat\]' "$c/helix.conf" || fail "the include's other sections were lost"
    [ ! -L "$home/moonraker/moonraker/components/helix_print.py" ]
}

setup_read_only_components() {
    local home="$1" os_id="$2"
    setup_plain_home "$home"
    printf 'ID=%s\nNAME="test"\n' "$os_id" > "$BATS_TEST_TMPDIR/os-release"
    printf '/dev/root / auto ro 1 0\n' > "$BATS_TEST_TMPDIR/fstab"
    mkdir -p "$BATS_TEST_TMPDIR/proc"
    printf 'nodev\tproc\nnodev\toverlay\n' > "$BATS_TEST_TMPDIR/proc/filesystems"
    printf '/dev/root / ext4 rw 0 0\n/dev/data %s ext4 rw,relatime 0 0\n/dev/sq %s squashfs ro,relatime 0 0\n' \
        "$BATS_TEST_TMPDIR" "$home/moonraker/moonraker/components" > "$BATS_TEST_TMPDIR/proc/mounts"
    mock_command_script "mount" "printf '%s\\n' \"\$*\" >> '$BATS_TEST_TMPDIR/mount.log'
for last; do :; done
chmod 0755 \"\$last\""
    chmod 0555 "$home/moonraker/moonraker/components"
}

# install.sh, auto, against the host setup_read_only_components built.
run_read_only_install() {
    local home="$1"
    run env HOME="$home" HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc" \
        HELIX_OS_RELEASE="$BATS_TEST_TMPDIR/os-release" HELIX_FSTAB="$BATS_TEST_TMPDIR/fstab" \
        HELIX_COMPONENTS_OVERLAY_DIR="$BATS_TEST_TMPDIR/overlay" \
        sh "$SCRIPT" --no-restart --auto
    chmod 0755 "$home/moonraker/moonraker/components"
}

@test "auto install on a components dir it cannot write fails and writes nothing" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    local name os mounts want home="$BATS_TEST_TMPDIR/home"
    while IFS='|' read -r name os mounts want; do
        rm -rf "$home" "$BATS_TEST_TMPDIR/config.before"
        setup_read_only_components "$home" "$os"
        mounts=${mounts//COMP/$home/moonraker/moonraker/components}
        [ -z "$mounts" ] || printf '%b\n' "$mounts" > "$BATS_TEST_TMPDIR/proc/mounts"
        local c="$home/printer_data/config"
        cp -R "$c" "$BATS_TEST_TMPDIR/config.before"
        cp "$BATS_TEST_TMPDIR/fstab" "$BATS_TEST_TMPDIR/fstab.before"
        run_read_only_install "$home"
        [ "$status" -eq "$want" ] || fail "row: $name: exit $status, want $want: $output"
        [ "$want" -eq 5 ] || ! contains "read-only" "$output" || fail "row: $name: blamed a read-only filesystem"
        [ ! -e "$home/moonraker/moonraker/components/helix_print.py" ] || fail "row: $name: linked"
        [ ! -e "$BATS_TEST_TMPDIR/mount.log" ] || fail "row: $name: mounted"
        cmp -s "$BATS_TEST_TMPDIR/fstab.before" "$BATS_TEST_TMPDIR/fstab" || fail "row: $name: fstab changed"
        diff -r "$BATS_TEST_TMPDIR/config.before" "$c" || fail "row: $name: the config dir changed"
    done <<'ROWS'
read-only firmware|debian||5
unwritable to this user only|debian|/dev/root / ext4 rw 0 0|1
COSMOS, overlay layer would sit on the root filesystem|cosmos|/dev/root / ext4 rw 0 0\n/dev/sq COMP squashfs ro 0 0|5
ROWS
}

@test "on COSMOS, auto install puts an overlay over read-only components, lists it in fstab, and links the plugin" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    local home="$BATS_TEST_TMPDIR/home"
    setup_read_only_components "$home" cosmos
    local comp="$home/moonraker/moonraker/components" ov="$BATS_TEST_TMPDIR/overlay"
    local opts="lowerdir=$comp,upperdir=$ov/upper,workdir=$ov/work"

    run_read_only_install "$home"

    [ "$status" -eq 0 ] || fail "install failed: $output"
    [ "$(cat "$BATS_TEST_TMPDIR/mount.log")" = "-t overlay overlay -o $opts $comp" ] \
        || fail "mount ran as: $(cat "$BATS_TEST_TMPDIR/mount.log")"
    [ -d "$ov/upper" ] && [ -d "$ov/work" ] || fail "no overlay layer dirs under $ov"
    grep -qxF "overlay $comp overlay $opts 0  0" "$BATS_TEST_TMPDIR/fstab" \
        || fail "fstab has no matching overlay line: $(cat "$BATS_TEST_TMPDIR/fstab")"
    [ -L "$comp/helix_print.py" ] || fail "no plugin link"
    grep -q '^\[helix_print\]' "$home/printer_data/config/moonraker.conf"

    # A second install over a fresh read-only mount lists the overlay once.
    chmod 0555 "$comp"
    run_read_only_install "$home"
    [ "$status" -eq 0 ] || fail "re-install failed: $output"
    [ "$(grep -c '^overlay ' "$BATS_TEST_TMPDIR/fstab")" -eq 1 ] || fail "fstab lists the overlay twice"
}

@test "uninstall leaves an overlay on the components dir that is not ours mounted" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    local home="$BATS_TEST_TMPDIR/home" comp ov="$BATS_TEST_TMPDIR/overlay"
    setup_read_only_components "$home" cosmos
    comp="$home/moonraker/moonraker/components"
    run_read_only_install "$home"
    [ "$status" -eq 0 ] || fail "install failed: $output"
    printf 'overlay %s overlay rw,lowerdir=%s,upperdir=/vendor/upper,workdir=/vendor/work 0 0\n' \
        "$comp" "$comp" >> "$BATS_TEST_TMPDIR/proc/mounts"
    mock_command_script "umount" "printf '%s\\n' \"\$*\" >> '$BATS_TEST_TMPDIR/umount.log'"

    run env HOME="$home" HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc" \
        HELIX_OS_RELEASE="$BATS_TEST_TMPDIR/os-release" HELIX_FSTAB="$BATS_TEST_TMPDIR/fstab" \
        HELIX_COMPONENTS_OVERLAY_DIR="$ov" sh "$SCRIPT" --no-restart --uninstall-auto

    [ "$status" -eq 0 ] || fail "uninstall failed: $output"
    [ ! -e "$BATS_TEST_TMPDIR/umount.log" ] || fail "unmounted: $(cat "$BATS_TEST_TMPDIR/umount.log")"
    [ -d "$ov" ] || fail "removed the layer of an overlay still mounted"
}

@test "on COSMOS, both uninstalls drop the overlay's fstab line, unmount it and remove its layer" {
    [ "$(id -u)" -ne 0 ] || skip "running as root ignores the read-only mode"
    local home="$BATS_TEST_TMPDIR/home" mode
    local comp="$home/moonraker/moonraker/components" ov="$BATS_TEST_TMPDIR/overlay"
    for mode in --uninstall-auto --uninstall; do
        setup_read_only_components "$home" cosmos
        printf '# the vendor line after ours\n/a /b none bind 0  0\n' > "$BATS_TEST_TMPDIR/fstab.tail"
        # The vendor's last line has no final newline.
        printf '/etc/klipper/plugins /p none bind 0  0' > "$BATS_TEST_TMPDIR/fstab"
        echo '/etc/klipper/plugins /p none bind 0  0' > "$BATS_TEST_TMPDIR/fstab.before"
        run_read_only_install "$home"
        [ "$status" -eq 0 ] || fail "install failed: $output"
        grep -qx '/etc/klipper/plugins /p none bind 0  0' "$BATS_TEST_TMPDIR/fstab" || fail "vendor line changed"
        cat "$BATS_TEST_TMPDIR/fstab.tail" >> "$BATS_TEST_TMPDIR/fstab"
        cat "$BATS_TEST_TMPDIR/fstab.tail" >> "$BATS_TEST_TMPDIR/fstab.before"
        printf 'overlay %s overlay rw,relatime,lowerdir=%s,upperdir=%s/upper,workdir=%s/work 0 0\n' \
            "$comp" "$comp" "$ov" "$ov" >> "$BATS_TEST_TMPDIR/proc/mounts"
        mock_command_script "umount" "printf '%s\\n' \"\$*\" >> '$BATS_TEST_TMPDIR/umount.log'"

        run env HOME="$home" HELIX_PROC_ROOT="$BATS_TEST_TMPDIR/proc" \
            HELIX_OS_RELEASE="$BATS_TEST_TMPDIR/os-release" HELIX_FSTAB="$BATS_TEST_TMPDIR/fstab" \
            HELIX_COMPONENTS_OVERLAY_DIR="$ov" sh "$SCRIPT" --no-restart "$mode"

        [ "$status" -eq 0 ] || fail "$mode: exit $status: $output"
        [ ! -L "$comp/helix_print.py" ] || fail "$mode left the plugin link"
        diff "$BATS_TEST_TMPDIR/fstab.before" "$BATS_TEST_TMPDIR/fstab" || fail "$mode: fstab not as before the install"
        [ "$(cat "$BATS_TEST_TMPDIR/umount.log")" = "$comp" ] \
            || fail "$mode: umount ran as: $(cat "$BATS_TEST_TMPDIR/umount.log")"
        [ ! -e "$ov" ] || fail "$mode left the overlay layer"
        rm -f "$BATS_TEST_TMPDIR/umount.log" "$BATS_TEST_TMPDIR/mount.log"
    done
}

@test "install refuses, and writes nothing, when the config or the plugin link is unusable" {
    [ "$(id -u)" -ne 0 ] || skip "root reads and writes everything"
    local name flags want home="$BATS_TEST_TMPDIR/home" real_ln
    real_ln=$(command -v ln)
    while IFS='|' read -r name flags want; do
        echo "row: $name"
        rm -rf "$home" "$BATS_TEST_TMPDIR/config.before" "$BATS_TEST_TMPDIR/bin/ln"
        setup_moonraker_as "$home" 4242 4242
        local c="$home/printer_data/config"
        case $name in
            "conf not writable"*) chmod 0444 "$c/moonraker.conf" ;;
            # The components dir stays mode 755, as a read-only mount looks to root.
            "no link"*) mock_command_script "ln" "for a; do case \"\$a\" in */components/*) echo \"ln: \$a: Read-only file system\" >&2; exit 1;; esac; done; exec '$real_ln' \"\$@\"" ;;
            "unreadable tree"*) chmod 0700 "$PERM_TMP/app" ;;
            "unreadable file"*) chmod 0600 "$PERM_TMP/app/moonraker-plugin/helix_3mf.py" ;;
        esac
        cp -R "$c" "$BATS_TEST_TMPDIR/config.before"
        # shellcheck disable=SC2086
        run_perm_install "$home" $flags
        chmod 0644 "$c/moonraker.conf"
        [ "$status" -eq 1 ] || fail "row: $name: exit $status: $output"
        contains "$want" "$output"
        [ ! -L "$home/moonraker/moonraker/components/helix_print.py" ] || fail "row: $name: linked"
        [ -n "$flags" ] && { diff -r "$BATS_TEST_TMPDIR/config.before" "$c" || fail "row: $name: config changed"; }
    done <<ROWS
conf not writable|--no-restart --auto|Cannot write to $home/printer_data/config/moonraker.conf
no link, auto|--no-restart --auto|Cannot write to components directory
no link, interactive||Cannot write to components directory
unreadable tree, auto|--no-restart --auto|cannot read
unreadable tree, interactive||cannot read
unreadable file|--no-restart --auto|helix_3mf.py
ROWS
}

# A cat that fails part-way through writing a config file: the first bytes of
# a staged copy reach its stdout, then it errors. Any other cat runs normally.
mock_cat_failing_midway() {
    local real
    real=$(command -v cat)
    mock_command_script "cat" "case \"\$1\" in *.tmp|*.helixtmp*) head -c 12 \"\$1\"; exit 1;; esac
exec $real \"\$@\""
}

# An awk that fails part-way through the section removal's rewrite; any other
# awk runs normally.
mock_awk_failing_midway() {
    local real
    real=$(command -v awk)
    mock_command_script "awk" "case \"\$*\" in *'skip = 1'*|*'done = 1'*) printf '[server]\\n'; exit 1;; esac
exec $real \"\$@\""
}

# An awk whose write to a file stops short and still exits 0, as BusyBox awk
# does on a full disk, for the section removal's rewrite. Output into a pipe
# comes through whole; any other awk runs normally.
mock_awk_cut_short_exiting_0() {
    local real
    real=$(command -v awk)
    mock_command_script "awk" "case \"\$*\" in *'skip = 1'*)
    if [ -f /dev/stdout ]; then $real \"\$@\" | head -c 30; exit 0; fi ;; esac
exec $real \"\$@\""
}

@test "a section removal whose write fails leaves moonraker.conf whole and no staging file" {
    local mock want home="$BATS_TEST_TMPDIR/home"
    while IFS='|' read -r mock want; do
        rm -rf "$home" "$BATS_TEST_TMPDIR/bin/awk" "$BATS_TEST_TMPDIR/bin/cat"
        setup_instrumented_home "$home"
        local c="$home/printer_data/config"
        write_original_printer_cfg "$c/printer.cfg"
        cp "$c/moonraker.conf" "$BATS_TEST_TMPDIR/conf.before"
        "$mock"
        run env HOME="$home" sh "$SCRIPT" --no-restart --uninstall-auto
        [ -z "$want" ] || [ "$status" -eq "$want" ] || fail "row: $mock: exit $status: $output"
        if [ -n "$want" ]; then
            cmp -s "$BATS_TEST_TMPDIR/conf.before" "$c/moonraker.conf" || fail "row: $mock: moonraker.conf replaced"
        fi
        # Removed or left in place, but never cut short.
        grep -qx 'host: 0.0.0.0' "$c/moonraker.conf" && grep -qx '\[octoprint_compat\]' "$c/moonraker.conf" \
            || fail "row: $mock: moonraker.conf damaged: $(cat "$c/moonraker.conf")"
        [ -z "$(find "$c" -name 'moonraker.conf.*tmp*')" ] || fail "row: $mock: staging file left"
    done <<'ROWS'
mock_awk_cut_short_exiting_0|2
mock_cat_failing_midway|
mock_awk_failing_midway|2
ROWS
}

@test "a section rewrite through a symlinked config keeps the link" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_instrumented_home "$home"
    local c="$home/printer_data/config"
    write_original_printer_cfg "$c/printer.cfg"
    mkdir -p "$home/real"
    mv "$c/moonraker.conf" "$home/real/moonraker.conf"
    ln -s "$home/real/moonraker.conf" "$c/moonraker.conf"

    run env HOME="$home" sh "$SCRIPT" --no-restart --uninstall-auto
    [ "$status" -eq 0 ] || fail "uninstall failed: $output"

    [ -L "$c/moonraker.conf" ] || fail "the symlink was replaced by a file"
    refute_grep '^\[helix_print\]' "$home/real/moonraker.conf"
    grep -q '^\[octoprint_compat\]' "$home/real/moonraker.conf"
}

@test "install and uninstall cycles restore moonraker.conf" {
    local home="$BATS_TEST_TMPDIR/home" conf want cycle
    for conf in '[server]\nhost: 0.0.0.0\n\n[authorization]\ntrusted_clients:\n    127.0.0.1\n' \
        '[server]\nhost: 0.0.0.0'; do
        rm -rf "$home"
        setup_plain_home "$home"
        local c="$home/printer_data/config"
        printf '%b' "$conf" > "$c/moonraker.conf"
        want=$(cat "$c/moonraker.conf")
        for cycle in 1 2; do
            run env HOME="$home" sh "$SCRIPT" --no-restart --auto
            [ "$status" -eq 0 ] || fail "$conf: install $cycle failed: $output"
            run env HOME="$home" sh "$SCRIPT" --no-restart --uninstall-auto
            [ "$status" -eq 0 ] || fail "$conf: uninstall $cycle failed: $output"
        done
        [ "$(cat "$c/moonraker.conf")" = "$want" ] || fail "$conf drifted: $(cat "$c/moonraker.conf")"
    done
}

@test "install and uninstall keep only the newest of their own backups, and nobody else's" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_plain_home "$home"
    local c="$home/printer_data/config"
    printf 'mine\n' > "$c/moonraker.conf.bak.20200101_000000"
    printf 'old\n' > "$c/moonraker.conf.bak.helix.20200101_000001"

    run env HOME="$home" sh "$SCRIPT" --no-restart --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    run env HOME="$home" sh "$SCRIPT" --no-restart --uninstall-auto
    [ "$status" -eq 0 ] || fail "uninstall failed: $output"

    grep -qx mine "$c/moonraker.conf.bak.20200101_000000" || fail "deleted a backup it did not make"
    local backups
    backups=$(find "$c" -name 'moonraker.conf.bak.helix.*' | wc -l | tr -d ' ')
    [ "$backups" -eq 1 ] || fail "want 1 backup of ours, have: $(ls "$c")"
    [ ! -e "$c/moonraker.conf.bak.helix.20200101_000001" ]
    # The survivor is the uninstall's: the file with the section in it.
    grep -q '^\[helix_print\]' "$c"/moonraker.conf.bak.helix.* || fail "kept the wrong backup"
}

@test "installing turns a disabled [helix_print] on, in moonraker.conf or an included file" {
    local name file conf home="$BATS_TEST_TMPDIR/home"
    while IFS='|' read -r name file conf; do
        rm -rf "$home"
        setup_plain_home "$home"
        local c="$home/printer_data/config"
        printf '%b' "$conf" > "$c/$file"
        [ "$file" = moonraker.conf ] || printf '[server]\nhost: 0.0.0.0\n\n[include %s]\n' "$file" > "$c/moonraker.conf"
        run env HOME="$home" sh "$SCRIPT" --no-restart --auto
        [ "$status" -eq 0 ] || fail "row: $name: $output"
        [ "$(count_helix_sections "$c")" -eq 1 ] || fail "row: $name: duplicate section"
        grep -qx 'enabled: True' "$c/$file" || fail "row: $name: not enabled: $(cat "$c/$file")"
        ! grep -qiE '^[[:space:]]*enabled[[:space:]]*[:=][[:space:]]*(false|no)' "$c/$file" || fail "row: $name: still disabled"
        [ -L "$home/moonraker/moonraker/components/helix_print.py" ] || fail "row: $name: not linked"
        if [ "$file" = moonraker.conf ]; then
            grep -qx 'cleanup_delay: 3600' "$c/$file" && grep -q '^\[octoprint_compat\]' "$c/$file" \
                || fail "row: $name: neighbors lost"
        else
            [ "$(grep -c . "$c/moonraker.conf")" -eq 3 ] || fail "row: $name: moonraker.conf was edited"
        fi
    done <<'ROWS'
False in moonraker.conf|moonraker.conf|[server]\nhost: 0.0.0.0\n\n[helix_print]\nenabled: False\ncleanup_delay: 3600\n\n[octoprint_compat]\n
no in an include|helix.conf|[helix_print]\n  Enabled = no\n
ROWS
}

@test "installing over an enabled section leaves the config untouched" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_plain_home "$home"
    local c="$home/printer_data/config"
    printf '[server]\nhost: 0.0.0.0\n\n[helix_print]\nenabled: True\n# enabled: False\n' > "$c/moonraker.conf"
    cp "$c/moonraker.conf" "$BATS_TEST_TMPDIR/conf.before"

    run env HOME="$home" sh "$SCRIPT" --no-restart --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"

    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$c/moonraker.conf" || fail "edited: $(cat "$c/moonraker.conf")"
    [ -z "$(find "$c" -name 'moonraker.conf.bak.*')" ] || fail "backed up a file it did not change"
}

@test "a git-clone updater entry is dropped by install and by uninstall" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_plain_home "$home"
    local c="$home/printer_data/config"
    cp "$c/moonraker.conf" "$BATS_TEST_TMPDIR/conf.before"
    printf '\n#~# --- HelixPrint Plugin ---\n[helix_print]\n# enabled: True\n\n[update_manager helix_print]\ntype: git_repo\npath: %s/helix_print\nmanaged_services: moonraker\n' \
        "$home" >> "$c/moonraker.conf"
    ln -s "$REPO_ROOT/moonraker-plugin/helix_print.py" "$home/moonraker/moonraker/components/helix_print.py"
    run env HOME="$home" sh "$SCRIPT" --no-restart --uninstall-auto
    [ "$status" -eq 0 ] || fail "uninstall failed: $output"
    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$c/moonraker.conf" ||
        fail "moonraker.conf differs: $(diff "$BATS_TEST_TMPDIR/conf.before" "$c/moonraker.conf")"

    printf '[server]\nhost: 0.0.0.0\n\n[update_manager helix_print]\ntype: git_repo\npath: ~/helix_print\n\n[octoprint_compat]\n' \
        > "$c/moonraker.conf"
    run env HOME="$home" sh "$SCRIPT" --no-restart --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    refute_grep '^\[update_manager helix_print\]' "$c/moonraker.conf"
    grep -q '^\[octoprint_compat\]' "$c/moonraker.conf" || fail "lost the next section"
    [ "$(count_helix_sections "$c")" -eq 1 ]
}

# A plugin installed from an INSTALL_DIR that has since moved: the link names
# the old tree, the [helix_print] section is in place.
setup_moved_install() {
    local home="$1"
    setup_plain_home "$home"
    printf '\n[helix_print]\n' >> "$home/printer_data/config/moonraker.conf"
    ln -s "$home/old-helixscreen/moonraker-plugin/helix_print.py" \
        "$home/moonraker/moonraker/components/helix_print.py"
}

# 3 = relinked, 0 = already current, 4 = not ours to touch. "old" is a link into a
# HelixScreen install that has moved away, "live" one that still exists, "git" a
# checkout of the plugin, "copy" a regular file.
@test "relink re-points only a link that is ours, and drops a git checkout's updater entry" {
    local name flag kind section want target home="$BATS_TEST_TMPDIR/home" got
    local ours; ours="$(dirname "$SCRIPT")/helix_print.py"
    while IFS='|' read -r name flag kind section want target; do
        rm -rf "$home"
        setup_plain_home "$home"
        local c="$home/printer_data/config" link="$home/moonraker/moonraker/components/helix_print.py"
        local old="$home/old-helixscreen/moonraker-plugin/helix_print.py"
        [ -z "$section" ] || printf '\n[helix_print]\n' >> "$c/moonraker.conf"
        case $kind in
            old) ln -s "$old" "$link" ;;
            live) rm -rf "$home"; setup_live_other_install "$home" ;;
            current) ln -s "$ours" "$link" ;;
            git|git-live|git-current|git-copy) rm -rf "$home"; setup_git_clone_install "$home" ;;
            copy) printf '# copied by hand\n' > "$link" ;;
        esac
        case $kind in
            git-live) mkdir -p "$home/helix_print/moonraker-plugin"
                printf '# a checkout\n' > "$home/helix_print/moonraker-plugin/helix_print.py" ;;
            git-current) ln -sf "$ours" "$link" ;;
            git-copy) rm "$link"; printf '# copied by hand\n' > "$link" ;;
        esac
        rm -rf "$BATS_TEST_TMPDIR/config.before"
        cp -R "$c" "$BATS_TEST_TMPDIR/config.before"
        run env HOME="$home" sh "$SCRIPT" --no-restart "$flag"
        [ "$status" -eq "$want" ] || fail "row: $name: exit $status, want $want: $output"
        got=""
        if [ -L "$link" ]; then got=$(readlink "$link"); elif [ -e "$link" ]; then got=file; fi
        target=${target/OURS/$ours}
        target=${target/OLD/$old}
        [ "$got" = "$target" ] || fail "row: $name: link '$got', want '$target'"
        case $kind in
            git|git-current) assert_updater_entry_stripped "$c" ;;
            git-live) ;;
            *) diff -r "$BATS_TEST_TMPDIR/config.before" "$c" || fail "row: $name: relink edited the config" ;;
        esac
        if [ "$name" = "git checkout" ]; then
            [[ "$output" == *"$home/helix_print/moonraker-plugin"*"can be removed"* ]] || fail "no note on the old checkout: $output"
        fi
    done <<'ROWS'
moved install|--relink|old|yes|3|OURS
git checkout|--relink|git|yes|3|OURS
git checkout, live|--relink|git-live|yes|3|OURS
git checkout, link current|--relink|git-current|yes|0|OURS
git checkout, copied file|--relink|git-copy|yes|4|file
link current|--relink|current|yes|0|OURS
another live install|--relink|live|yes|4|OLD
another live install, owner|--relink-owner|live|yes|3|OURS
never linked|--relink|none|yes|4|
no section|--relink|old||4|OLD
copied file|--relink|copy|yes|4|file
ROWS
}

# A plugin installed by the git-clone remote installer: the link names a
# checkout in ~/helix_print, which an [update_manager helix_print] entry keeps
# tracking the repository's main branch.
setup_git_clone_install() {
    local home="$1"
    setup_plain_home "$home"
    local c="$home/printer_data/config"
    printf '[server]\nhost: 0.0.0.0\n\n[helix_print]\n\n[update_manager helix_print]\ntype: git_repo\norigin: https://github.com/prestonbrown/helixscreen.git\npath: %s/helix_print\nprimary_branch: main\nmanaged_services: moonraker\n\n[octoprint_compat]\n' \
        "$home" > "$c/moonraker.conf"
    printf '[server]\nhost: 0.0.0.0\n\n[helix_print]\n\n[octoprint_compat]\n' > "$BATS_TEST_TMPDIR/conf.want"
    cp "$c/moonraker.conf" "$BATS_TEST_TMPDIR/conf.before"
    ln -s "$home/helix_print/moonraker-plugin/helix_print.py" \
        "$home/moonraker/moonraker/components/helix_print.py"
}

# The updater section is gone, a backup holds the file as it was, and every
# other byte of the file is unchanged.
assert_updater_entry_stripped() {
    local c="$1"
    cmp -s "$BATS_TEST_TMPDIR/conf.want" "$c/moonraker.conf" ||
        fail "moonraker.conf: $(diff "$BATS_TEST_TMPDIR/conf.want" "$c/moonraker.conf")"
    local backups
    backups=$(find "$c" -name 'moonraker.conf.bak.helix.*')
    [ "$(printf '%s\n' "$backups" | grep -c .)" -eq 1 ] || fail "backups: $backups"
    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$backups" || fail "backup differs from the original"
}

# The link names a live install at ~/old-helixscreen: a copy run beside the
# printer's install, or the tree a migration to a new install root left behind.
setup_live_other_install() {
    local home="$1"
    setup_moved_install "$home"
    mkdir -p "$home/old-helixscreen/moonraker-plugin" "$home/old-helixscreen/bin"
    printf '# the other install\n' > "$home/old-helixscreen/moonraker-plugin/helix_print.py"
    printf '' > "$home/old-helixscreen/bin/helix-screen"
}

@test "relink from outside a Forge-X chroot judges and writes the link as Moonraker sees it" {
    local root="$BATS_TEST_TMPDIR/fx"
    setup_forgex_layout "$root"
    forgex_install "$root"
    local chroot="$root/data/.mod/.forge-x"
    local link="$chroot/root/moonraker-env/moonraker/components/helix_print.py"
    local other=/opt/config/mod_data/old-helixscreen want
    relink() {
        run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" \
            sh "$chroot$FORGEX_PLUGIN/install.sh" --no-restart --relink
    }
    # 3 relinks a dead install's link, 0 finds it current.
    ln -sf "$other/moonraker-plugin/helix_print.py" "$link"
    for want in 3 0; do
        relink
        [ "$status" -eq "$want" ] || fail "want $want, got $status: $output"
        [ "$(readlink "$link")" = "$FORGEX_PLUGIN/helix_print.py" ] || fail "link: $(readlink "$link")"
    done
    # Live only inside the chroot: from outside it the link's text dangles.
    mkdir -p "$chroot$other/moonraker-plugin" "$chroot$other/bin"
    printf '# the other install\n' > "$chroot$other/moonraker-plugin/helix_print.py"
    : > "$chroot$other/bin/helix-screen"
    ln -sf "$other/moonraker-plugin/helix_print.py" "$link"
    relink
    [ "$status" -eq 4 ] || fail "want 4 (not ours), got $status: $output"
    [ "$(readlink "$link")" = "$other/moonraker-plugin/helix_print.py" ] || fail "link: $(readlink "$link")"
}

# The app on the host side of Forge-X's bind mount: its tree and the chroot's
# view of it are two paths to the same files. A hard link stands in for the
# bind mount, so the two paths resolve apart and name one inode.
setup_forgex_bind_mounted_app() {
    local root="$1"
    local chroot="$root/data/.mod/.forge-x"
    local host="$root/opt/config/mod_data/helixscreen/moonraker-plugin"
    mkdir -p "$(dirname "$host")" "$chroot$host"
    cp -R "$REPO_ROOT/moonraker-plugin" "$host"
    ln "$host/helix_print.py" "$chroot$host/helix_print.py"
    printf '%s' "$host"
}

@test "relink from the host side of a Forge-X bind mount finds its own link current" {
    local root="$BATS_TEST_TMPDIR/fx"
    setup_forgex_layout "$root"
    local host
    host=$(setup_forgex_bind_mounted_app "$root")
    local link="$root/data/.mod/.forge-x/root/moonraker-env/moonraker/components/helix_print.py"
    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" sh "$host/install.sh" --no-restart --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    [ "$(readlink "$link")" = "$host/helix_print.py" ] || fail "setup: link $(readlink "$link")"

    local run_no
    for run_no in 1 2; do
        run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" sh "$host/install.sh" --no-restart --relink
        [ "$status" -eq 0 ] || fail "relink run $run_no: want 0 (current), got $status: $output"
    done

    rm "$link"
    run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" sh "$host/install.sh" --relink-later
    [ "$status" -ne 0 ] || fail "an unknown option passed: $output"
    [ ! -L "$link" ] || fail "an unknown option installed the plugin"
}

@test "an include cycle through .. is walked once" {
    local c="$BATS_TEST_TMPDIR/cfg"
    mkdir -p "$c/conf.d"
    printf '[server]\n\n[include conf.d/*.conf]\n' > "$c/moonraker.conf"
    printf '[helix_print]\n\n[include ../moonraker.conf]\n' > "$c/conf.d/a.conf"

    run timeout 10 sh -c '. "$1"; moonraker_conf_files "$2"' sh \
        "$REPO_ROOT/moonraker-plugin/helix_print_conf.sh" "$c/moonraker.conf"
    [ "$status" -eq 0 ] || fail "walk did not end (status $status)"
    [ "$(printf '%s\n' "$output" | wc -l)" -eq 2 ] || fail "files: $(printf '%s\n' "$output" | head -n 4)"
}

@test "a restart Moonraker refuses is reported as still needed, never as complete" {
    local name flag home="$BATS_TEST_TMPDIR/home" want want2
    while IFS='|' read -r flag want want2; do
        echo "row: $flag"
        rm -rf "$home" "$BATS_TEST_TMPDIR/mr"
        if [ "$flag" = --auto ]; then setup_plain_home "$home"; else setup_instrumented_home "$home"; fi
        mock_moonraker_http "$BATS_TEST_TMPDIR/mr"
        : > "$BATS_TEST_TMPDIR/mr/refuse"
        run env HOME="$home" sh "$SCRIPT" "$flag"
        [ "$status" -eq 0 ] || fail "row: $flag: $output"
        contains "$want" "$output"
        contains "$want2" "$output"
        if printf '%s' "$output" | grep -qi 'complete'; then fail "row: $flag: claimed completion: $output"; fi
    done <<'ROWS'
--auto|Moonraker refused to restart (403)|Restart Moonraker or reboot the printer to load the HelixPrint plugin
--uninstall-auto|Moonraker refused to restart|keeps it loaded until it restarts
ROWS
}

@test "after asking Moonraker to restart in place, the wait skips the instance that is still stopping" {
    local log="$BATS_TEST_TMPDIR/curl.log" n="$BATS_TEST_TMPDIR/info.count"
    # /server/info answers the first look, then the stopping instance answers
    # around one probe it was too busy for, goes quiet, and the new one answers.
    mock_command_script "curl" "case \"\$1\" in --version) echo 'curl 8.5.0 (x86_64-pc-linux-gnu)'; exit 0;; esac
printf '%s\\n' \"\$*\" >> '$log'
case \"\$*\" in *server/info*) c=\$((\$(cat '$n' 2>/dev/null || echo 0) + 1)); echo \"\$c\" > '$n'
    case \"\$c\" in 3 | 5 | 6) printf '\\n000'; exit 7 ;; esac ;;
esac
printf '\\n200'"
    mock_fake_clock

    run_moonraker_restart config
    [ "$status" -eq 0 ] || fail "want 0, got $status: $output"
    contains "Asked Moonraker to restart itself" "$output"
    [ "$(cat "$n")" -eq 7 ] || fail "the wait read /server/info $(cat "$n") times, want 7 (before, old, busy, old, down, down, new)"
    contains "Moonraker is ready" "$output"
}

@test "an auto install restarts and waits on the port moonraker.conf or an include names" {
    local home="$BATS_TEST_TMPDIR/home" log="$BATS_TEST_TMPDIR/mr/log"
    setup_plain_home "$home"
    local c="$home/printer_data/config"
    printf '[webcam]\nport: 8080\n\n[include server.conf]\r\n' > "$c/moonraker.conf"
    printf '[server]\nport = 80\r\n' > "$c/server.conf"
    mock_moonraker_http "$BATS_TEST_TMPDIR/mr"

    run env HOME="$home" sh "$SCRIPT" --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    grep -qx 'POST http://127.0.0.1:80/server/restart' "$log" || fail "restart not on port 80: $(cat "$log")"
    [ "$(grep -c 'GET http://127.0.0.1:80/server/info' "$log")" -ge 2 ] || fail "wait not on port 80: $(cat "$log")"
    if grep -q ':7125' "$log"; then fail "reached for 7125: $(cat "$log")"; fi
}

setup_moonraker_as() {
    local home="$1" uid="$2" groups="$3"
    setup_plain_home "$home"
    mkdir -p "$home/proc/700"
    printf '%s\0' python3 "$home/moonraker/moonraker/moonraker.py" -d "$home/printer_data" \
        > "$home/proc/700/cmdline"
    printf 'Name:\tpython3\nUid:\t%s\t%s\t%s\t%s\nGid:\t%s\t%s\t%s\t%s\nGroups:\t%s\n' \
        "$uid" "$uid" "$uid" "$uid" "${groups%% *}" "${groups%% *}" "${groups%% *}" "${groups%% *}" \
        "$groups" > "$home/proc/700/status"
    [ -n "${PERM_TMP:-}" ] || PERM_TMP=$(mktemp -d /tmp/helix-plugin-perm.XXXXXX)
    chmod 0755 "$PERM_TMP"
    rm -rf "$PERM_TMP/app"
    mkdir -p "$PERM_TMP/app"
    cp -R "$REPO_ROOT/moonraker-plugin" "$PERM_TMP/app/"
    chmod 0755 "$PERM_TMP/app" "$PERM_TMP/app/moonraker-plugin"
    chmod 0644 "$PERM_TMP/app/moonraker-plugin"/*.py
}

teardown() {
    [ -z "${PERM_TMP:-}" ] || rm -rf "$PERM_TMP"
}

# Run the copy of install.sh under $PERM_TMP with HOME $1 and the rest as arguments.
run_perm_install() {
    local home="$1"
    shift
    run env HOME="$home" HELIX_PROC_ROOT="$home/proc" sh "$PERM_TMP/app/moonraker-plugin/install.sh" "$@"
}

@test "auto install accepts a plugin the Moonraker user reads as owner, group or other" {
    [ "$(id -u)" -ne 0 ] || skip "root reads everything"
    local home="$BATS_TEST_TMPDIR/home" me grp
    me=$(id -u)
    grp=$(id -g)

    setup_moonraker_as "$home" 4242 4242
    run_perm_install "$home" --no-restart --auto
    [ "$status" -eq 0 ] || fail "other: $output"

    rm -rf "$home"
    setup_moonraker_as "$home" "$me" "$grp"
    chmod 0700 "$PERM_TMP/app"
    run_perm_install "$home" --no-restart --auto
    [ "$status" -eq 0 ] || fail "owner: $output"

    rm -rf "$home"
    setup_moonraker_as "$home" 4242 "4243 $grp"
    chmod 0750 "$PERM_TMP/app"
    run_perm_install "$home" --no-restart --auto
    [ "$status" -eq 0 ] || fail "group: $output"
}

@test "relink refuses to point the link at a plugin the Moonraker user cannot read" {
    [ "$(id -u)" -ne 0 ] || skip "root reads everything"
    local home="$BATS_TEST_TMPDIR/home"
    setup_moonraker_as "$home" 4242 4242
    printf '\n[helix_print]\n' >> "$home/printer_data/config/moonraker.conf"
    ln -s "$home/old/moonraker-plugin/helix_print.py" "$home/moonraker/moonraker/components/helix_print.py"
    chmod 0700 "$PERM_TMP/app"

    run_perm_install "$home" --no-restart --relink
    [ "$status" -eq 1 ] || fail "want 1, got $status: $output"
    [ "$(readlink "$home/moonraker/moonraker/components/helix_print.py")" = "$home/old/moonraker-plugin/helix_print.py" ]
}

@test "an auto install during a print leaves Moonraker running and says it needs a restart after the print" {
    local home="$BATS_TEST_TMPDIR/home" state
    for state in printing paused; do
        echo "row: $state"
        rm -rf "$home" "$BATS_TEST_TMPDIR/mr"
        setup_plain_home "$home"
        mock_moonraker_http "$BATS_TEST_TMPDIR/mr"
        printf '%s' "$state" > "$BATS_TEST_TMPDIR/mr/print_state"

        run env HOME="$home" sh "$SCRIPT" --auto
        [ "$status" -eq 0 ] || fail "$state: install failed: $output"
        [ -L "$home/moonraker/moonraker/components/helix_print.py" ] || fail "$state: no link"
        if grep -q '^POST' "$BATS_TEST_TMPDIR/mr/log"; then fail "$state: restarted Moonraker mid-print"; fi
        contains "needs a restart after the print" "$output"
        if printf '%s' "$output" | grep -qi 'complete'; then fail "$state: claimed completion: $output"; fi
    done
}

@test "an auto install on a K1 asks Moonraker to restart itself and never runs its fake systemctl" {
    local home="$BATS_TEST_TMPDIR/home" log="$BATS_TEST_TMPDIR/service.log"
    setup_plain_home "$home"
    mkdir -p "$BATS_TEST_TMPDIR/run"
    # K1 firmware's systemctl is a script that exits 0 for anything.
    mock_command_script "systemctl" "echo \"systemctl \$*\" >> '$log'; exit 0"
    mock_command_script "sudo" "echo \"sudo \$*\" >> '$log'; exec \"\$@\""
    mock_moonraker_http "$BATS_TEST_TMPDIR/mr"
    bundled_version > "$BATS_TEST_TMPDIR/mr/new_version"

    run env HOME="$home" sh "$SCRIPT" --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    grep -qx 'POST http://127.0.0.1:7125/server/restart' "$BATS_TEST_TMPDIR/mr/log" || fail "no self-restart request: $output"
    [ ! -e "$log" ] || fail "ran a service manager: $(cat "$log")"
    contains "Asked Moonraker to restart itself" "$output"
    contains "Auto-install complete" "$output"
}

@test "running_moonraker_process knows Moonraker as moonraker.py or as a python module, and nothing else" {
    local p="$BATS_TEST_TMPDIR/proc" conf_sh="$REPO_ROOT/moonraker-plugin/helix_print_conf.sh" argv want
    for argv in "python3 -m moonraker.moonraker -d /d|-m moonraker.moonraker" \
                "/usr/bin/python3.11 -X no_debug_ranges -m moonraker|-m moonraker" \
                "python3 -mmoonraker|-m moonraker" \
                "/home/pi/moonraker-env/bin/python /home/pi/moonraker/moonraker/moonraker.py -d x|/home/pi/moonraker/moonraker/moonraker.py" \
                "python3 -m http.server 7125|" \
                "vi /home/pi/moonraker/moonraker/moonraker.py|" \
                "python3 -m pip install moonraker|"; do
        rm -rf "$p"
        mkdir -p "$p/42"
        want="${argv#*|}"
        # shellcheck disable=SC2086  # the words are the argv
        printf '%s\0' ${argv%|*} > "$p/42/cmdline"
        run env HELIX_PROC_ROOT="$p" sh -c '. "$1"; running_moonraker_process | sed -n 2p' sh "$conf_sh"
        [ "$output" = "$want" ] || fail "${argv%|*}: want '$want', got '$output'"
    done
}

# On a 4-core board short of memory, a process started per /proc entry outlasts
# the app's timeout.
@test "relink starts no more programs on a host with more processes" {
    local root="$BATS_TEST_TMPDIR/k1" log="$BATS_TEST_TMPDIR/started" tool pid few
    setup_creality_k1_layout "$root"
    printf '[helix_print]\n' >> "$root/usr/data/printer_data/config/moonraker.conf"
    ln -s "$(dirname "$SCRIPT")/helix_print.py" \
        "$root/usr/data/moonraker/moonraker/moonraker/components/helix_print.py"
    for tool in tr awk sed grep dirname basename readlink cat cut head tail; do
        mock_command_script "$tool" "echo $tool >> '$log'; exec $(command -v "$tool") \"\$@\""
    done
    relink() {
        : > "$log"
        run env HOME="$root/home" HELIX_PROC_ROOT="$root/proc" sh "$SCRIPT" --no-restart --relink-owner
        [ "$status" -eq 0 ] || fail "want 0 (current), got $status: $output"
    }
    relink
    few=$(wc -l < "$log")
    [ "$few" -gt 0 ] || fail "nothing was counted"
    for pid in $(seq 2000 2020); do
        mkdir "$root/proc/$pid"
        printf '%s\0' /usr/bin/python3 "/opt/daemon$pid.py" -c x > "$root/proc/$pid/cmdline"
    done
    relink
    [ "$(wc -l < "$log")" -eq "$few" ] || fail "$few programs, then $(wc -l < "$log")"
}

# moonraker_restart MODE against mock_moonraker_http's Moonraker at
# $BATS_TEST_TMPDIR/mr on port 7125, with any further args after MODE.
run_moonraker_restart() {
    local mode="$1"
    shift
    run sh -c '. "$1"; shift; i() { echo "INFO $*"; }; w() { echo "WARN $*"; }
        moonraker_restart "$1" http://127.0.0.1:7125 i w "$2"' sh \
        "$REPO_ROOT/moonraker-plugin/helix_print_conf.sh" "$mode" "$@"
}

# The version in the repo's helix_print.py, which install.sh reports bundled.
bundled_version() {
    sed -n 's/^PLUGIN_VERSION = "\([^"]*\)"$/\1/p' "$PLUGIN_PY"
}

@test "moonraker_restart: a 401 answers; the print state cannot be checked, unless the caller says the printer is idle" {
    mock_moonraker_http "$BATS_TEST_TMPDIR/mr"
    : > "$BATS_TEST_TMPDIR/mr/auth"

    run_moonraker_restart config
    [ "$status" -eq 6 ] || fail "want 6, got $status: $output"
    if grep -q '^POST' "$BATS_TEST_TMPDIR/mr/log"; then fail "restarted with no print check"; fi
    contains "Moonraker requires a login" "$output"

    : > "$BATS_TEST_TMPDIR/mr/log"
    HELIX_JOB_STATE=idle run_moonraker_restart config
    grep -qx 'POST http://127.0.0.1:7125/server/restart' "$BATS_TEST_TMPDIR/mr/log" ||
        fail "an idle printer was not restarted: $(cat "$BATS_TEST_TMPDIR/mr/log")"
    grep -q 'print_stats' "$BATS_TEST_TMPDIR/mr/log" || fail "took the caller's word without asking"
    # Moonraker refuses the restart without a login too.
    [ "$status" -eq 9 ] || fail "want 9, got $status: $output"
    contains "Moonraker refused to restart (401)" "$output"
}

@test "moonraker_restart: a print holds it (4), whatever the caller claims" {
    local name state claim
    while IFS='|' read -r name state claim; do
        mock_moonraker_http "$BATS_TEST_TMPDIR/mr"
        rm -f "$BATS_TEST_TMPDIR/mr/print_state"
        [ -z "$state" ] || printf '%s' "$state" > "$BATS_TEST_TMPDIR/mr/print_state"
        : > "$BATS_TEST_TMPDIR/mr/log"
        HELIX_JOB_STATE="$claim" run_moonraker_restart plugin "$(bundled_version)"
        [ "$status" -eq 4 ] || fail "row: $name: want 4, got $status: $output"
        if grep -q '^POST' "$BATS_TEST_TMPDIR/mr/log"; then fail "row: $name: restarted mid-print"; fi
    done <<'ROWS'
printing|printing|
paused|paused|
caller holds a job||active
caller says idle mid-print|printing|idle
ROWS
}

@test "--restart-moonraker restarts Moonraker's service only when the plugin differs, running no service manager" {
    local home="$BATS_TEST_TMPDIR/home" log="$BATS_TEST_TMPDIR/service.log" mr="$BATS_TEST_TMPDIR/mr" cmd bounce
    setup_plain_home "$home"
    for cmd in systemctl sudo service; do
        mock_command_script "$cmd" "echo \"$cmd \$*\" >> '$log'; exit 0"
    done
    mock_moonraker_http "$mr"
    # An unanswered version probe restarts the service too, never in place (#2252).
    for bounce in "" yes; do
        echo 0.0.1 > "$mr/version"
        bundled_version > "$mr/new_version"
        [ -z "$bounce" ] || : > "$mr/bounce"
        : > "$mr/log"
        run env HOME="$home" sh "$SCRIPT" --restart-moonraker
        [ "$status" -eq 0 ] || fail "bounce=$bounce: want 0, got $status: $output"
        grep -qx 'POST http://127.0.0.1:7125/machine/services/restart?service=moonraker' "$mr/log" ||
            fail "bounce=$bounce: no service restart: $(cat "$mr/log")"
        if grep -q 'POST .*/server/restart' "$mr/log"; then fail "an in-place restart keeps the old plugin"; fi
    done
    [ ! -e "$log" ] || fail "ran a service manager: $(cat "$log")"

    bundled_version > "$mr/version"
    : > "$mr/log"
    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 0 ] || fail "current: want 0, got $status: $output"
    if grep -q '^POST' "$mr/log"; then fail "restarted for the version it runs: $(cat "$mr/log")"; fi
}

@test "--restart-moonraker exits 9 when Moonraker refuses, 3 when it still runs the old plugin" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_plain_home "$home"
    mock_moonraker_http "$BATS_TEST_TMPDIR/mr"
    echo 0.0.1 > "$BATS_TEST_TMPDIR/mr/version"

    : > "$BATS_TEST_TMPDIR/mr/refuse"
    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 9 ] || fail "refused: want 9, got $status: $output"
    contains "Restart Moonraker or reboot the printer to finish the plugin update" "$output"

    rm "$BATS_TEST_TMPDIR/mr/refuse"
    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 3 ] || fail "unchanged: want 3, got $status: $output"
    contains "still runs the old HelixPrint plugin" "$output"
    contains "Restart Moonraker or reboot the printer to finish the plugin update" "$output"
}

@test "a plugin Moonraker runs none of is loaded by an in-place restart, and a failed load is said" {
    local home="$BATS_TEST_TMPDIR/home" mr="$BATS_TEST_TMPDIR/mr"
    setup_plain_home "$home"
    mock_moonraker_http "$mr"
    run env HOME="$home" sh "$SCRIPT" --auto
    [ "$status" -eq 0 ] || fail "install failed: $output"
    grep -qx 'POST http://127.0.0.1:7125/server/restart' "$mr/log" || fail "no in-place restart: $(cat "$mr/log")"
    if grep -q 'services/restart' "$mr/log"; then fail "restarted the service for a plugin it never loaded"; fi
    contains "did not load the HelixPrint plugin" "$output"
    if printf '%s' "$output" | grep -qi 'complete'; then fail "claimed completion with no plugin loaded: $output"; fi

    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 3 ] || fail "not loaded: want 3, got $status: $output"
    if printf '%s' "$output" | grep -q 'old HelixPrint plugin'; then fail "blamed an old plugin that never ran: $output"; fi

    bundled_version > "$mr/new_version"
    rm -f "$mr/version"
    run env HOME="$home" sh "$SCRIPT" --auto
    contains "Auto-install complete" "$output"
    rm -f "$mr/version"
    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 0 ] || fail "want 0, got $status: $output"
}

@test "--restart-moonraker does not take one unanswered probe after an inert service restart for a restart (#2252)" {
    local home="$BATS_TEST_TMPDIR/home" mr="$BATS_TEST_TMPDIR/mr"
    setup_plain_home "$home"
    mock_moonraker_http "$mr"
    echo 0.0.1 > "$mr/version"
    bundled_version > "$mr/new_version"
    : > "$mr/inert"
    # The first status probe after the service restart goes unanswered, once.
    mv "$BATS_TEST_TMPDIR/bin/curl" "$BATS_TEST_TMPDIR/bin/curl.mock"
    mock_command_script "curl" "case \"\$*\" in *services/restart*) : > '$mr/posted' ;; esac
case \"\$*\" in *helix/status*)
    if [ -e '$mr/posted' ] && [ ! -e '$mr/missed' ]; then : > '$mr/missed'; printf '\\n000'; exit 28; fi ;;
esac
exec '$BATS_TEST_TMPDIR/bin/curl.mock' \"\$@\""

    run env HOME="$home" sh "$SCRIPT" --restart-moonraker

    [ -e "$mr/missed" ] || fail "the probe was never missed: $(cat "$mr/log")"
    [ "$status" -eq 8 ] || fail "want 8, got $status: $output"
    contains "Moonraker did not restart" "$output"
}

mock_fast_service_restart() {
    local d="$1" bin="$BATS_TEST_TMPDIR/bin" body
    mv "$bin/curl" "$bin/curl.inner"
    echo 30 > "$d/samples"
    body="d='$d' inner='$bin/curl.inner'
$(cat <<'MOCK'
case "$*" in
    *machine/proc_stats*)
        echo "GET proc_stats" >> "$d/log"
        n=$(cat "$d/samples") stats='' i=0
        while [ "$i" -lt "$n" ]; do
            stats="$stats${stats:+,}{\"time\":$i}"
            i=$((i + 1))
        done
        printf '{"result":{"moonraker_stats":[%s]}}\n200' "$stats"
        exit 0 ;;
esac
"$inner" "$@"
rc=$?
case "$*" in
    *POST*machine/services/restart*)
        if [ ! -e "$d/inert" ] && [ ! -e "$d/refuse" ]; then
            rm -f "$d/bounce"
            echo 1 > "$d/samples"
        fi ;;
esac
exit $rc
MOCK
)"
    mock_command_script "curl" "$body"
}

@test "--restart-moonraker exits 3, not 8, when a quick service restart still runs the old plugin" {
    local home="$BATS_TEST_TMPDIR/home" mr="$BATS_TEST_TMPDIR/mr"
    setup_plain_home "$home"
    mock_moonraker_http "$mr"
    echo 0.0.1 > "$mr/version"
    mock_fast_service_restart "$mr"

    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 3 ] || fail "want 3, got $status: $output"
    contains "still runs the old HelixPrint plugin" "$output"
    grep -qx 'POST http://127.0.0.1:7125/machine/services/restart?service=moonraker' "$mr/log" ||
        fail "no service restart: $(cat "$mr/log")"

    # The same samples with a restart that does nothing still read as no service.
    : > "$mr/inert"
    echo 30 > "$mr/samples"
    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 8 ] || fail "inert: want 8, got $status: $output"
}

@test "--restart-moonraker restarts the service Moonraker names as its own, and none when that is unclear" {
    local home="$BATS_TEST_TMPDIR/home" mr="$BATS_TEST_TMPDIR/mr" info
    setup_plain_home "$home"
    mock_moonraker_http "$mr"
    echo 0.0.1 > "$mr/version"
    bundled_version > "$mr/new_version"
    printf '%s' '{"result":{"system_info":{"available_services":["klipper-2","moonraker","moonraker-2"],"instance_ids":{"moonraker":"moonraker-2","klipper":"klipper-2"}}}}' > "$mr/system_info"

    run env HOME="$home" sh "$SCRIPT" --restart-moonraker
    [ "$status" -eq 0 ] || fail "want 0, got $status: $output"
    grep -qx 'POST http://127.0.0.1:7125/machine/services/restart?service=moonraker-2' "$mr/log" ||
        fail "did not restart its own unit: $(cat "$mr/log")"

    # No service manager behind Moonraker; then a default name beside another
    # Moonraker's unit, which may be someone else's printer.
    for info in '{"result":{"system_info":{"provider":"none","available_services":[],"instance_ids":{"moonraker":"moonraker","klipper":"klipper"}}}}' \
        '{"result":{"system_info":{"available_services":["klipper","moonraker","moonraker-2"],"instance_ids":{"moonraker":"moonraker","klipper":"klipper"}}}}'; do
        echo 0.0.1 > "$mr/version"
        printf '%s' "$info" > "$mr/system_info"
        : > "$mr/log"
        run env HOME="$home" sh "$SCRIPT" --restart-moonraker
        [ "$status" -eq 8 ] || fail "$info: want 8, got $status: $output"
        if grep -q '^POST' "$mr/log"; then fail "$info: restarted a guessed service: $(cat "$mr/log")"; fi
        contains "Restart Moonraker or reboot the printer to finish the plugin update" "$output"
    done
}

# A moonraker-timelapse checkout with the two files its installer links.
setup_timelapse_checkout() {
    mkdir -p "$1/component" "$1/klipper_macro"
    printf '# timelapse component\n' > "$1/component/timelapse.py"
    printf '[gcode_macro TIMELAPSE_TAKE_FRAME]\ngcode:\n' > "$1/klipper_macro/timelapse.cfg"
}

@test "link-timelapse links only a timelapse checkout, never over a user's regular file" {
    local home="$BATS_TEST_TMPDIR/home"
    setup_plain_home "$home"
    mkdir -p "$home/moonraker-timelapse"
    local c="$home/printer_data/config" link="$home/moonraker/moonraker/components/timelapse.py"
    run env HOME="$home" sh "$SCRIPT" --link-timelapse "$home/moonraker-timelapse"
    [ "$status" -eq 1 ] || fail "want 1, got $status: $output"
    [ ! -e "$link" ] || fail "linked anyway"

    setup_timelapse_checkout "$home/moonraker-timelapse"
    printf 'mine\n' > "$c/timelapse.cfg"
    cp "$c/moonraker.conf" "$BATS_TEST_TMPDIR/conf.before"
    run env HOME="$home" sh "$SCRIPT" --link-timelapse "$home/moonraker-timelapse"
    [ "$status" -eq 0 ] || fail "link failed ($status): $output"
    [ "$(readlink "$link")" = "$home/moonraker-timelapse/component/timelapse.py" ] || fail "component link"
    [ "$(cat "$c/timelapse.cfg")" = "mine" ] || fail "replaced the user's macro file"
    cmp -s "$BATS_TEST_TMPDIR/conf.before" "$c/moonraker.conf" || fail "edited moonraker.conf"

    rm "$link"
    printf 'copied\n' > "$link"
    run env HOME="$home" sh "$SCRIPT" --link-timelapse "$home/moonraker-timelapse"
    [ "$status" -eq 1 ] || fail "want 1 over a regular file, got $status: $output"
    [ "$(cat "$link")" = "copied" ] || fail "replaced it"
}
