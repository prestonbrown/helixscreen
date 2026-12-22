#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for install_permission_rules (permissions.sh), ensure-polkit-rule.sh
# and remove_permission_rules (uninstall.sh).
# Covers udev backlight rules, polkit NetworkManager rules and the polkit
# logind power-off/reboot rule.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Source modules (reset source guards so each test gets a fresh load)
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _HELIX_PERMISSIONS_SOURCED _HELIX_SERVICE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/service.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/permissions.sh"

    # Set required globals
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export KLIPPER_USER="biqu"

    # Create install dir with config files
    mkdir -p "$INSTALL_DIR/config"
    cp "$WORKTREE_ROOT/config/99-helixscreen-backlight.rules" "$INSTALL_DIR/config/"
    cp "$WORKTREE_ROOT/config/helixscreen-network.pkla" "$INSTALL_DIR/config/"
    cp "$WORKTREE_ROOT/config/ensure-polkit-rule.sh" "$INSTALL_DIR/config/"

    # ensure-polkit-rule.sh writes under this instead of /etc/polkit-1
    export HELIX_POLKIT_DIR="$BATS_TEST_TMPDIR/etc/polkit-1"

    # Mock systemctl to prevent restarting real services (e.g., polkit) on dev machines
    mock_command "systemctl" ""
    # ensure-polkit-rule.sh picks .rules or .pkla from `pkaction --version`; the
    # host's polkit (0.105 on Ubuntu 22.04 runners) must not choose for the test.
    mock_command "pkaction" "pkaction version 124"
}

# Helper: create a SUDO wrapper that rewrites system paths to tmpdir
setup_sudo_redirect() {
    local wrapper="$BATS_TEST_TMPDIR/bin/sudo_redirect"
    mkdir -p "$(dirname "$wrapper")"
    cat > "$wrapper" << 'SUDOEOF'
#!/bin/sh
# Rewrite system paths to test tmpdir
new_args=""
for arg in "$@"; do
    case "$arg" in
        # The rule directories themselves too: `$SUDO test -d /etc/polkit-1/rules.d`
        # must ask the sandbox, not whether this host happens to run polkit.
        /etc/udev/rules.d | /etc/udev/rules.d/* | /etc/polkit-1/rules.d | /etc/polkit-1/rules.d/* | \
        /etc/polkit-1/localauthority/50-local.d | /etc/polkit-1/localauthority/50-local.d/*)
            arg="${BATS_TEST_TMPDIR}${arg}"
            ;;
    esac
    new_args="$new_args \"$arg\""
done
eval $new_args
SUDOEOF
    chmod +x "$wrapper"
    SUDO="$wrapper"
}

# Skipping for root/embedded platforms

@test "install_permission_rules writes no rule where the UI runs as root" {
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    local name platform user
    while IFS='|' read -r name platform user; do
        KLIPPER_USER="$user"
        run install_permission_rules "$platform"
        [ "$status" -eq 0 ] && [[ "$output" == *"running as root"* ]] &&
            [ -z "$(ls -A "$HELIX_POLKIT_DIR/rules.d")" ] || { echo "row: $name: $output"; return 1; }
    done <<'ROWS'
ad5m|ad5m|biqu
k1|k1|biqu
root user|pi|root
ROWS
}

@test "install_permission_rules under NoNewPrivileges warns only when the rules need repair" {
    _has_no_new_privs() { return 0; }
    _polkit_rule_exists() { return 0; }
    local name repair out
    for repair in 0 1; do
        echo "row: $repair"
        eval "_permission_rules_need_repair() { return $repair; }"
        out="$(install_permission_rules "pi" 2>&1)" || { echo "row: repair=$repair: failed"; return 1; }
        if [ "$repair" = 0 ]; then
            contains "need repair" "$out"
            contains "Wi-Fi may not work" "$out"
        else
            contains "NoNewPrivileges" "$out"
            [[ "$out" != *"need repair"* ]] || { echo "row: rules fine: $out"; return 1; }
        fi
    done
}

# Debian 12+ reads rules.d; Debian 11 has only the .pkla directory.
@test "install_permission_rules picks the rule format from the polkit directories it finds" {
    local rules="$HELIX_POLKIT_DIR/rules.d" pkla="$HELIX_POLKIT_DIR/localauthority/50-local.d"
    local name dirs want d
    setup_sudo_redirect
    mock_command "nmcli" ""
    mock_command "udevadm" ""
    log_warn() { echo "WARN: $*"; }
    export -f log_warn
    while IFS='|' read -r name dirs want; do
        echo "row: $name"
        rm -rf "$HELIX_POLKIT_DIR"
        mkdir -p "$HELIX_POLKIT_DIR"
        for d in $dirs; do mkdir -p "$HELIX_POLKIT_DIR/$d"; done
        [ "$name" != "stale pkla" ] || echo 'Identity=unix-user:@@HELIX_USER@@' > "$pkla/helixscreen-network.pkla"
        run install_permission_rules "pi"
        [ "$status" -eq 0 ] || { echo "row: $name: $output"; return 1; }
        case $want in
            pkla) grep -q "unix-user:biqu" "$pkla/helixscreen-network.pkla" &&
                    ! grep -q "@@" "$pkla/helixscreen-network.pkla" ;;
            rules) grep -q "polkit.addRule" "$rules/49-helixscreen-network.rules" &&
                    grep -q '"biqu"' "$rules/49-helixscreen-network.rules" &&
                    grep -q '"biqu"' "$rules/49-helixscreen-power.rules" &&
                    [ ! -e "$pkla/helixscreen-network.pkla" ] ;;
            *) [[ "$output" == *"polkit rules directory not found"* ]] ;;
        esac || { echo "row: $name: want $want: $output"; return 1; }
        [ "$name" != "stale pkla" ] || contains "Removed stale .pkla" "$output"
    done <<'ROWS'
Debian 11|localauthority/50-local.d|pkla
Debian 12|rules.d localauthority/50-local.d|rules
stale pkla|rules.d localauthority/50-local.d|rules
neither||none
ROWS
}

# Install-flow wiring (#1343)
#
# Every test above calls install_permission_rules() DIRECTLY, which is exactly
# why the missing call site survived review for so long: the function was
# correct, 34 tests were green, and nothing anywhere proved main() ever reached
# it. On a real Pi the udev rule was never copied, brightness stayed root:root
# 0644, and dimming and sleep failed with "Cannot write to ... (permission
# denied?)".
#
# These run the REAL main() with every other installer step replaced by a
# recorder, so the flow executes end to end without touching the machine and
# leaves a transcript of which steps ran, in which order, with which arguments.

# Replace every function the installer modules define with a recorder that
# appends "<name> <args>" to $FLOW_LOG and produces no output. Names come from
# the module sources rather than from `compgen -A function`, which would also
# sweep up bats' own internals and break the harness.
_stub_installer_steps() {
    local fn
    for fn in $(grep -h '^[A-Za-z_][A-Za-z0-9_]*[[:space:]]*()[[:space:]]*{' \
                    "$WORKTREE_ROOT"/scripts/lib/installer/*.sh \
                | sed 's/[[:space:]]*().*//' | sort -u); do
        case "$fn" in main|apply_install|download_step) continue ;; esac
        eval "${fn}() { printf '%s %s\n' '$fn' \"\$*\" >> \"\$FLOW_LOG\"; }"
    done
}

# Source main.sh, stub everything under main(), apply_install() and
# download_step(), and answer
# the few calls they actually branch on.
_setup_install_flow() {
    FLOW_LOG="$BATS_TEST_TMPDIR/flow.log"
    : > "$FLOW_LOG"
    export FLOW_LOG

    # main.sh installs `trap 'cleanup_on_success' EXIT INT TERM` and an ERR trap
    # at source time, which REPLACE the traps bats uses to report a test's
    # outcome. Left in place, a failing assertion in these tests produces no
    # "not ok" line at all - the test silently vanishes from the run and bats
    # only warns that it executed fewer tests than it expected. Save and restore.
    local saved_traps
    saved_traps=$(trap -p EXIT ERR)

    unset _HELIX_MAIN_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/main.sh"

    trap - EXIT INT TERM ERR
    eval "$saved_traps"

    _stub_installer_steps

    detect_platform() { echo "pi"; }
    get_download_platform() { echo "pi"; }
    detect_printer_model() { echo ""; }
    error_handler() { :; }
}

# Line number of a step's first appearance in the transcript, or empty.
_flow_line() {
    grep -n "^$1 " "$FLOW_LOG" | head -1 | cut -d: -f1
}

# The udev rule ships inside the release package, and udevadm must have applied
# it before the UI first writes the brightness.
@test "install and --update run permission rules and repair config ownership before start_service" {
    local args extract perm start write fix
    _setup_install_flow
    for args in "" --update; do
        : > "$FLOW_LOG"
        run main $args
        [ "$status" -eq 0 ] || { echo "row: main $args: $output"; return 1; }
        extract=$(_flow_line extract_release)
        perm=$(grep -n "^install_permission_rules pi$" "$FLOW_LOG" | head -1 | cut -d: -f1)
        start=$(_flow_line start_service)
        [ "${extract:-999}" -lt "${perm:-0}" ] && [ "$perm" -lt "${start:-0}" ] ||
            { echo "row: main $args: extract=$extract rules=$perm start=$start"; return 1; }
        write=$(grep -nE "^(setup_config_symlink|seed_update_channel) " "$FLOW_LOG" | tail -1 | cut -d: -f1)
        fix=$(_flow_line fix_user_config_ownership)
        [ "${write:-999}" -lt "${fix:-0}" ] && [ "$fix" -lt "$start" ] ||
            { echo "row: main $args: last config write=$write owner fix=$fix start=$start"; return 1; }
    done
}

# Steps that nothing else would notice missing: each runs on the named platform
# between the two steps beside it.
@test "install runs each platform step where the flow needs it" {
    local platform download call after before at lo hi
    _setup_install_flow
    detect_platform() { echo "$platform"; }
    get_download_platform() { echo "$download"; }
    get_latest_version() { echo v1.0.0; }
    while IFS='|' read -r platform download call after before; do
        : > "$FLOW_LOG"
        run main
        [ "$status" -eq 0 ] || { echo "row: $call: $output"; return 1; }
        at=$(grep -nE "^$call *$" "$FLOW_LOG" | head -1 | cut -d: -f1)
        lo=$(_flow_line "$after")
        hi=$(_flow_line "$before")
        [ -n "$at" ] && [ -n "$lo" ] && [ -n "$hi" ] && [ "$lo" -lt "$at" ] && [ "$at" -lt "$hi" ] ||
            { echo "row: $call: $after=$lo call=$at $before=$hi"; return 1; }
    done <<'ROWS'
m1|pi|download_release v1.0.0 pi|confirm_point|extract_release
pi|pi|open_plugin_to_moonraker|fix_install_ownership|start_service
pi|pi|install_qidi_3mf_thumbs|extract_release|start_service
k1|k1|record_k1_stock_ui_disable|extract_release|setup_config_symlink
pi|pi|setup_config_symlink quiet|seed_update_channel|start_service
pi|pi|retire_legacy_config_backups|start_service|print_summary
ROWS
}

# logind power-off/reboot rule (ensure-polkit-rule.sh)
#
# A service has no seat session, so logind answers its PowerOff/Reboot with
# "Interactive authentication required" unless a rule grants them.

POWER_IDS="org.freedesktop.login1.power-off
org.freedesktop.login1.power-off-multiple-sessions
org.freedesktop.login1.reboot
org.freedesktop.login1.reboot-multiple-sessions"

# A PATH holding only what ensure-polkit-rule.sh needs, so the host's own
# nmcli and pkaction cannot leak in. Pass "nmcli" to add a mock nmcli; set
# PKACTION_VERSION to add a mock pkaction that reports it.
_minimal_path() {
    local d="$BATS_TEST_TMPDIR/minbin" c
    mkdir -p "$d"
    for c in sh cat sed tr rm chmod head; do
        ln -sf "$(command -v "$c")" "$d/$c"
    done
    if [ "${1:-}" = "nmcli" ]; then
        printf '#!/bin/sh\nexit 0\n' > "$d/nmcli"
        chmod +x "$d/nmcli"
    fi
    if [ -n "${PKACTION_VERSION:-}" ]; then
        printf '#!/bin/sh\necho "pkaction version %s"\n' "$PKACTION_VERSION" > "$d/pkaction"
        chmod +x "$d/pkaction"
    fi
    echo "$d"
}

# Run ensure-polkit-rule.sh for <user> with a minimal PATH ($2 = "nmcli" adds one).
_run_ensure() {
    local mp
    mp="$(_minimal_path "${2:-}")"
    run env PATH="$mp" HELIX_POLKIT_DIR="$HELIX_POLKIT_DIR" \
        "$mp/sh" "$WORKTREE_ROOT/config/ensure-polkit-rule.sh" "$1"
}

@test "ensure-polkit-rule: power .rules grants exactly the four logind power-off/reboot ids" {
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    _run_ensure pbrown
    [ "$status" -eq 0 ]

    local rule="$HELIX_POLKIT_DIR/rules.d/49-helixscreen-power.rules"
    [ -f "$rule" ]
    grep -q 'subject.user === "pbrown"' "$rule"
    grep -q "polkit.Result.YES" "$rule"
    local id
    for id in $POWER_IDS; do
        echo "row: $id"
        grep -q "\"$id\"" "$rule"
    done
    # Nothing beyond them: no ignore-inhibit, so a block inhibitor holds
    [ "$(grep -o 'org\.freedesktop\.[A-Za-z0-9.-]*' "$rule" | sort -u | wc -l)" -eq 4 ]
    [ -z "$(grep ignore-inhibit "$rule")" ]
}

@test "ensure-polkit-rule: power .rules is valid JavaScript that grants only its user" {
    command -v node >/dev/null 2>&1 || skip "node not installed"
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    _run_ensure pbrown
    [ "$status" -eq 0 ]

    run node -e '
const polkit = { Result: { YES: "yes" }, rules: [], addRule(f) { this.rules.push(f); } };
eval(require("fs").readFileSync(process.argv[1], "utf8"));
const f = polkit.rules[0];
const out = [
  f({ id: "org.freedesktop.login1.power-off" }, { user: "pbrown" }),
  f({ id: "org.freedesktop.login1.reboot-multiple-sessions" }, { user: "pbrown" }),
  f({ id: "org.freedesktop.login1.hibernate" }, { user: "pbrown" }),
  f({ id: "org.freedesktop.login1.power-off-ignore-inhibit" }, { user: "pbrown" }),
  f({ id: "org.freedesktop.login1.power-off" }, { user: "other" }),
];
console.log(out.join(","));
' "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-power.rules"
    [ "$status" -eq 0 ]
    [ "$output" = "yes,yes,,," ]
}

@test "ensure-polkit-rule: moonraker .rules grants only restart of moonraker.service to its user" {
    command -v node >/dev/null 2>&1 || skip "node not installed"
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    _run_ensure pbrown
    [ "$status" -eq 0 ]

    run node -e '
const polkit = { Result: { YES: "yes" }, rules: [], addRule(f) { this.rules.push(f); } };
eval(require("fs").readFileSync(process.argv[1], "utf8"));
const f = polkit.rules[0];
const act = (unit, verb) => ({ id: "org.freedesktop.systemd1.manage-units",
                               lookup: (k) => (k === "unit" ? unit : verb) });
const out = [
  f(act("moonraker.service", "restart"), { user: "pbrown" }),
  f(act("moonraker.service", "start"), { user: "pbrown" }),
  f(act("moonraker.service", "stop"), { user: "pbrown" }),
  f(act("klipper.service", "restart"), { user: "pbrown" }),
  f(act("moonraker.service", "restart"), { user: "other" }),
  f({ id: "org.freedesktop.systemd1.manage-unit-files", lookup: () => "moonraker.service" },
    { user: "pbrown" }),
];
console.log(out.join(","));
' "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-moonraker.rules"
    [ "$status" -eq 0 ]
    [ "$output" = "yes,,,,," ]
}

@test "ensure-polkit-rule: no moonraker rule where only .pkla works, and root gets none" {
    local pkla_dir="$HELIX_POLKIT_DIR/localauthority/50-local.d"
    mkdir -p "$pkla_dir"
    PKACTION_VERSION=0.105 _run_ensure pbrown
    [ "$status" -eq 0 ]
    [ -z "$(ls "$pkla_dir" | grep -i moonraker)" ]

    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    echo old > "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-moonraker.rules"
    _run_ensure root
    [ "$status" -eq 0 ]
    [ ! -e "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-moonraker.rules" ]
}

@test "ensure-polkit-rule writes what polkit's version, its directories and nmcli call for" {
    local rules="$HELIX_POLKIT_DIR/rules.d" pkla="$HELIX_POLKIT_DIR/localauthority/50-local.d"
    local name dirs version nmcli want d got
    while IFS='|' read -r name dirs version nmcli want; do
        rm -rf "$HELIX_POLKIT_DIR" "$BATS_TEST_TMPDIR/minbin"
        for d in $dirs; do mkdir -p "$HELIX_POLKIT_DIR/$d"; done
        PKACTION_VERSION="$version" _run_ensure pbrown $nmcli
        [ "$status" -eq 0 ] || { echo "row: $name: $output"; return 1; }
        got=$( (cd "$HELIX_POLKIT_DIR" 2>/dev/null && find . -type f | sed 's|.*/||' | LC_ALL=C sort | tr '\n' ' ') || true)
        [ "$got" = "${want:+$want }" ] || { echo "row: $name: wrote '$got', want '$want'"; return 1; }
    done <<'ROWS'
no nmcli|rules.d|124||49-helixscreen-moonraker.rules 49-helixscreen-power.rules
nmcli|rules.d|124|nmcli|49-helixscreen-moonraker.rules 49-helixscreen-network.rules 49-helixscreen-power.rules
0.106|rules.d localauthority/50-local.d|0.106||49-helixscreen-moonraker.rules 49-helixscreen-power.rules
124 with both dirs|rules.d localauthority/50-local.d|124|nmcli|49-helixscreen-moonraker.rules 49-helixscreen-network.rules 49-helixscreen-power.rules
0.105 with both dirs|rules.d localauthority/50-local.d|0.105|nmcli|helixscreen-network.pkla helixscreen-power.pkla
only pkla dir|localauthority/50-local.d|||helixscreen-power.pkla
0.105 with only rules.d|rules.d|0.105||
no polkit directory||124|nmcli|
ROWS
}

# The 49- and 50- network rules both count as present and are left as found.
@test "ensure-polkit-rule keeps an existing network rule and still writes the power rule" {
    local n name
    for n in 49 50; do
        echo "row: $n"
        rm -rf "$HELIX_POLKIT_DIR"
        mkdir -p "$HELIX_POLKIT_DIR/rules.d"
        name="$n-helixscreen-network.rules"
        echo "// existing $n" > "$HELIX_POLKIT_DIR/rules.d/$name"
        _run_ensure pbrown nmcli
        [ "$status" -eq 0 ]
        [ -f "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-power.rules" ] || { echo "row: $n: no power rule"; return 1; }
        [ "$(cat "$HELIX_POLKIT_DIR/rules.d/$name")" = "// existing $n" ] || { echo "row: $n: rewritten"; return 1; }
        [ "$(ls "$HELIX_POLKIT_DIR"/rules.d/*network* | wc -l)" -eq 1 ] || { echo "row: $n: second rule"; return 1; }
    done
}

@test "ensure-polkit-rule: the rules it writes name the user and the power actions" {
    local pkla="$HELIX_POLKIT_DIR/localauthority/50-local.d/helixscreen-power.pkla"
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    _run_ensure pbrown nmcli
    grep -q 'subject.user === "pbrown"' "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-network.rules"
    # A .rules install drops a power .pkla left from before; a .pkla grants each action.
    mkdir -p "${pkla%/*}"
    echo stale > "$pkla"
    _run_ensure pbrown
    [ ! -f "$pkla" ]
    rm -rf "$HELIX_POLKIT_DIR/rules.d"
    _run_ensure pbrown
    grep -q '^Identity=unix-user:pbrown$' "$pkla"
    grep -q '^ResultAny=yes$' "$pkla"
    grep -qxF "Action=$(printf '%s' "$POWER_IDS" | tr '\n' ';')" "$pkla"
}

@test "ensure-polkit-rule: power rule is rewritten for a changed user, and left alone when current" {
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    local rule="$HELIX_POLKIT_DIR/rules.d/49-helixscreen-power.rules"

    _run_ensure olduser
    grep -q '"olduser"' "$rule"

    _run_ensure pbrown
    [ "$status" -eq 0 ]
    grep -q '"pbrown"' "$rule"
    [ -z "$(grep '"olduser"' "$rule")" ]
    contains "installed" "$output"

    # A second run with the same user rewrites nothing
    _run_ensure pbrown
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

@test "ensure-polkit-rule: root gets no rule and loses a previous user's power grant" {
    local pkla_dir="$HELIX_POLKIT_DIR/localauthority/50-local.d"
    mkdir -p "$HELIX_POLKIT_DIR/rules.d" "$pkla_dir"
    echo old > "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-power.rules"
    echo old > "$pkla_dir/helixscreen-power.pkla"
    echo old > "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-moonraker.rules"
    echo net > "$HELIX_POLKIT_DIR/rules.d/49-helixscreen-network.rules"
    _run_ensure root nmcli
    [ "$status" -eq 0 ]
    [ "$(cd "$HELIX_POLKIT_DIR" && find . -type f)" = ./rules.d/49-helixscreen-network.rules ]
}

@test "ensure-polkit-rule writes rules for a plausible user name and none for a hostile one" {
    local name ok rules="$HELIX_POLKIT_DIR/rules.d"
    while IFS='/' read -r ok name; do
        echo "row: $ok"
        rm -rf "$HELIX_POLKIT_DIR"
        mkdir -p "$rules"
        _run_ensure "$name" nmcli
        [ "$status" -eq 0 ] || { echo "row: '$name': status $status"; return 1; }
        if [ "$ok" = yes ]; then
            grep -qF "subject.user === \"$name\"" "$rules/49-helixscreen-power.rules" ||
                { echo "row: '$name': no rule"; return 1; }
        else
            contains "refusing user name" "$output"
            [ -z "$(ls -A "$rules")" ] || { echo "row: '$name': wrote a rule"; return 1; }
        fi
    done <<'ROWS'
yes/pbrown
yes/_svc
yes/biqu-2
yes/machine$
no/evil") || true; ignored
no/Pbrown
no/1abc
no/a b
no/a$b
no/-x
ROWS
}

@test "ensure-polkit-rule: an unwritable rules.d does not fail the service start" {
    [ "$(id -u)" != "0" ] || skip "root can write a 0555 directory"
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    chmod 555 "$HELIX_POLKIT_DIR/rules.d"
    _run_ensure pbrown nmcli
    chmod 755 "$HELIX_POLKIT_DIR/rules.d"
    [ "$status" -eq 0 ]
    [[ "$output" == *"cannot write"* ]]
}

@test "service unit runs ensure-polkit-rule.sh as root on every start" {
    grep -qx 'ExecStartPre=+@@INSTALL_DIR@@/config/ensure-polkit-rule.sh @@HELIX_USER@@' \
        "$WORKTREE_ROOT/config/helixscreen.service"
}

# logind power-off/reboot rule through the installer and uninstaller

@test "remove_permission_rules: removes the power rule in both formats" {
    unset _HELIX_UNINSTALL_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh"
    setup_sudo_redirect

    local rules_dir="$BATS_TEST_TMPDIR/etc/polkit-1/rules.d"
    local pkla_dir="$BATS_TEST_TMPDIR/etc/polkit-1/localauthority/50-local.d"
    local udev_dir="$BATS_TEST_TMPDIR/etc/udev/rules.d"
    mkdir -p "$rules_dir" "$pkla_dir" "$udev_dir"
    local f
    for f in "$rules_dir/49-helixscreen-power.rules" "$pkla_dir/helixscreen-power.pkla" \
             "$rules_dir/49-helixscreen-moonraker.rules" \
             "$rules_dir/49-helixscreen-network.rules" "$rules_dir/50-helixscreen-network.rules" \
             "$pkla_dir/helixscreen-network.pkla" "$udev_dir/99-helixscreen-backlight.rules"; do
        echo x > "$f"
    done
    echo keep > "$rules_dir/10-network-manager.rules"

    remove_permission_rules

    [ -z "$(ls -A "$pkla_dir")" ]
    [ -z "$(ls -A "$udev_dir")" ]
    [ "$(ls -A "$rules_dir")" = "10-network-manager.rules" ]
}

@test "uninstall: both uninstall paths call remove_permission_rules" {
    [ "$(grep -c '^ *remove_permission_rules$' "$WORKTREE_ROOT/scripts/lib/installer/uninstall.sh")" -eq 2 ]
}

@test "install_permission_rules: a power rule that could not be written is reported, with the reason" {
    [ "$(id -u)" != "0" ] || skip "root can write a 0555 directory"
    mkdir -p "$HELIX_POLKIT_DIR/rules.d"
    chmod 555 "$HELIX_POLKIT_DIR/rules.d"
    mock_command "udevadm" ""
    local mp
    mp="$(_minimal_path)"

    PATH="$BATS_TEST_TMPDIR/bin:$mp" run install_permission_rules "pi"
    chmod 755 "$HELIX_POLKIT_DIR/rules.d"
    [ "$status" -eq 0 ]
    contains "cannot write" "$output"
    contains "Failed to install power-off/reboot polkit rule" "$output"
    [[ "$output" != *"Installed power-off/reboot polkit rule"* ]]
}

@test "install_permission_rules: a host without polkit says so instead of reporting a failed write" {
    # Armbian on the BTT CB1 ships no polkitd: neither rule directory exists,
    # so there is nowhere to write a rule and nothing that would read one.
    mock_command "udevadm" ""
    local mp
    mp="$(_minimal_path)"

    PATH="$BATS_TEST_TMPDIR/bin:$mp" run install_permission_rules "pi"
    [ "$status" -eq 0 ]
    [ ! -e "$HELIX_POLKIT_DIR" ]
    contains "polkit is not installed" "$output"
    contains "polkitd" "$output"
    [[ "$output" != *"Failed to install power-off/reboot polkit rule"* ]]
}
