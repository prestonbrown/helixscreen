#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for systemd service file templating
# Verifies placeholders exist in template and substitution works correctly

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
SERVICE_TEMPLATE="$WORKTREE_ROOT/config/helixscreen.service"

setup() {
    load helpers
    mock_command_script "killall" 'exit 0'
    # These tests substitute template placeholders with GNU-style `sed -i EXPR`.
    install_gnu_sed_shim
}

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

@test "platform hook ExecStartPre runs a platform's hook and survives a missing hooks file" {
    local dir body
    mkdir -p "$BATS_TEST_TMPDIR/inst/platform"
    echo "platform_stop_competing_uis() { echo ran > '$BATS_TEST_TMPDIR/ran'; }" > "$BATS_TEST_TMPDIR/inst/platform/hooks.sh"
    for dir in nonexistent inst; do
        body=$(grep 'platform_stop_competing_uis' "$SERVICE_TEMPLATE" |
            sed -e "s|^ExecStartPre=+/bin/sh -c '||" -e "s|'$||" -e "s|@@INSTALL_DIR@@|$BATS_TEST_TMPDIR/$dir|g")
        [ -n "$body" ] || fail "no hook line in the unit"
        run sh -c "$body"
        [ "$status" -eq 0 ] || fail "$dir: $output"
    done
    grep -q ran "$BATS_TEST_TMPDIR/ran"
}

@test "a vendor backlight tool is switched on, and its absence or failure never stops startup" {
    local body tool="$BATS_TEST_TMPDIR/lcd_bl_ctrl"
    body=$(grep '^ExecStartPre=+.*lcd_bl_ctrl' "$SERVICE_TEMPLATE" |
        sed -e "s|^ExecStartPre=+/bin/sh -c '||" -e "s|'$||" -e "s|/usr/bin/lcd_bl_ctrl|$tool|g")
    [ -n "$body" ] || fail "no backlight line in the unit"
    run sh -c "$body"
    [ "$status" -eq 0 ] || fail "without the tool: $output"
    printf '#!/bin/sh\necho "$@" > "%s.args"\nexit 1\n' "$tool" > "$tool"
    chmod +x "$tool"
    run sh -c "$body"
    [ "$status" -eq 0 ] || fail "failing tool: $output"
    [ "$(cat "$tool.args")" = 1 ]
}

@test "service template stops the update watcher before start and re-arms it after start and stop" {
    local line
    for line in 'ExecStartPre=.*systemctl stop' 'ExecStartPost=.*systemctl start' 'ExecStopPost=.*systemctl start'; do
        grep -q "$line helixscreen-update.path" "$SERVICE_TEMPLATE" || { echo "row: $line"; return 1; }
    done
    # Stopped before the chown, whose ctime change would fire PathChanged.
    [ "$(grep -n 'systemctl stop helixscreen-update.path' "$SERVICE_TEMPLATE" | head -1 | cut -d: -f1)" -lt \
        "$(grep -n 'chown -Rh' "$SERVICE_TEMPLATE" | head -1 | cut -d: -f1)" ]
}

@test "Exec* lines with shell operators must use /bin/sh -c wrapper" {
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
