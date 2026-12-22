#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for systemd service file templating
# Verifies placeholders exist in template and substitution works correctly

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
SERVICE_TEMPLATE="$WORKTREE_ROOT/config/helixscreen.service"

setup() {
    load helpers
    # helix-launcher.sh runs `killall helix-watchdog helix-screen ...`, which is
    # not scoped to this test. bats runs FILES in parallel, so an unmocked run
    # reaches across and kills the long-lived instance test_headless_display.bats
    # is driving - it dies cleanly mid-startup and that test fails for no reason
    # of its own.
    mock_command_script "killall" 'exit 0'
    # These tests substitute template placeholders with GNU-style `sed -i EXPR`.
    install_gnu_sed_shim
}

# --- Template placeholder tests ---

# The "no" rows each broke a real install: ProtectHome and PrivateTmp hide paths
# the app uses, and a root User= or After=multi-user.target stalls or escalates.
@test "service template has the directives installs depend on and none that broke them" {
    local want pattern
    while IFS=' ' read -r want pattern; do
        [ "$(grep -qiE "$pattern" "$SERVICE_TEMPLATE" && echo has || echo no)" = "$want" ] ||
            { echo "row: $want $pattern"; return 1; }
    done <<'ROWS'
has @@HELIX_USER@@
has @@HELIX_GROUP@@
has WorkingDirectory=@@INSTALL_DIR@@
has ExecStart=@@INSTALL_DIR@@
has ProtectSystem=strict
has ReadWritePaths=.*@@INSTALL_PARENT@@
has RuntimeDirectory=helixscreen
has SupplementaryGroups=video input render tty
has AmbientCapabilities=.*CAP_SYS_TTY_CONFIG
has AmbientCapabilities=.*CAP_SYS_BOOT
has ^After=plymouth-quit-wait.service
has ^WantedBy=multi-user.target
no ^User=root
no ProtectHome=read-only
no ^PrivateTmp=(true|yes|1|on)$
no ^After=multi-user.target
ROWS
}

# --- Substitution tests (copy to tmpdir, run sed, verify) ---

# --- SupplementaryGroups filtering tests ---
# These simulate the installer's group filtering logic

# --- Platform hook invocation ---
#
# The hook contract is shared with the SysV init script, which calls
# platform_stop_competing_uis on every start. A systemd platform whose unit
# never calls it leaves a vendor stock UI running against HelixScreen.

@test "platform hook ExecStartPre survives a missing hooks file" {
    # Platforms that ship no hook file must not fail the unit's start. Run the
    # template's own command body against an install dir that has no hooks.sh.
    local body
    body=$(grep 'platform_stop_competing_uis' "$SERVICE_TEMPLATE" \
           | sed -e "s|^ExecStartPre=+/bin/sh -c '||" -e "s|'$||" \
                 -e "s|@@INSTALL_DIR@@|$BATS_TEST_TMPDIR/nonexistent|g")
    [ -n "$body" ]

    run sh -c "$body"
    [ "$status" -eq 0 ]
}

@test "platform hook ExecStartPre calls the hook a platform does define" {
    local hooks_dir="$BATS_TEST_TMPDIR/inst/platform"
    mkdir -p "$hooks_dir"
    cat > "$hooks_dir/hooks.sh" <<EOF
platform_stop_competing_uis() { echo ran > "$BATS_TEST_TMPDIR/ran"; }
EOF

    local body
    body=$(grep 'platform_stop_competing_uis' "$SERVICE_TEMPLATE" \
           | sed -e "s|^ExecStartPre=+/bin/sh -c '||" -e "s|'$||" \
                 -e "s|@@INSTALL_DIR@@|$BATS_TEST_TMPDIR/inst|g")

    run sh -c "$body"
    [ "$status" -eq 0 ]
    grep -q ran "$BATS_TEST_TMPDIR/ran"
}

# --- Update watcher pause/resume (#470) ---

@test "service template stops the update watcher before start and re-arms it after start and stop" {
    local line
    for line in 'ExecStartPre=.*systemctl stop' 'ExecStartPost=.*systemctl start' 'ExecStopPost=.*systemctl start'; do
        grep -q "$line helixscreen-update.path" "$SERVICE_TEMPLATE" || { echo "row: $line"; return 1; }
    done
}

@test "update watcher stop comes before chown ExecStartPre" {
    # The stop must precede the chown to prevent ctime changes from
    # triggering PathChanged on release_info.json.
    local stop_line chown_line
    stop_line=$(grep -n 'systemctl stop helixscreen-update.path' "$SERVICE_TEMPLATE" | head -1 | cut -d: -f1)
    chown_line=$(grep -n 'chown -Rh' "$SERVICE_TEMPLATE" | head -1 | cut -d: -f1)
    [ -n "$stop_line" ] && [ -n "$chown_line" ]
    [ "$stop_line" -lt "$chown_line" ]
}

# --- Shell syntax safety tests (#495) ---

@test "Exec* lines with shell operators must use /bin/sh -c wrapper" {
    # systemd does NOT invoke a shell for Exec* commands. Shell operators like
    # 2>/dev/null, ||, &&, >, |, ; are silently passed as literal arguments,
    # causing systemctl to fail with "Invalid unit name" errors.
    # Every Exec* line that uses shell syntax MUST be wrapped in /bin/sh -c '...'.
    local failures=""
    while IFS= read -r line; do
        # Skip comments and empty lines
        [[ "$line" =~ ^[[:space:]]*# ]] && continue
        [[ -z "$line" ]] && continue
        # Only check Exec* directives
        [[ "$line" =~ ^Exec ]] || continue
        # Strip the Exec* prefix and optional + (root) prefix to get the command
        local cmd="${line#Exec*=}"
        cmd="${cmd#+}"
        # If the command uses shell operators but doesn't start with /bin/sh
        if echo "$cmd" | grep -qE '2>/dev/null|\|\||&&|[^>]>[^>]|\|[^|]|;' && \
           ! echo "$cmd" | grep -qE '^/bin/sh\b'; then
            failures="${failures}\n  ${line}"
        fi
    done < "$SERVICE_TEMPLATE"
    if [ -n "$failures" ]; then
        echo "Exec* lines use shell syntax without /bin/sh -c wrapper:${failures}"
        false
    fi
}

# --- Boot ordering tests (Plymouth, not multi-user.target) ---

# --- Substitution edge cases ---
