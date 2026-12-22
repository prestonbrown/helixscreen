#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for ensure_root_ssh in hooks-snapmaker-u1.sh.
#
# On stock Snapmaker U1 firmware, /etc/init.d/S50dropbear exits without starting
# dropbear on a retail build unless it is invoked as `start --force`, and the
# only caller of `--force` is the stock UI (/usr/bin/gui), which does so at
# startup when its Settings > Maintenance > Root Access toggle has stored
# "open_root": 1 under "system" in gui_config.json. HelixScreen disables
# /usr/bin/gui, so the hook carries that duty. PAXX Extended Firmware comments
# the --force gate out of S50dropbear and decides SSH from its own config, so
# the hook leaves it alone there.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
HOOK="$WORKTREE_ROOT/assets/config/platform/hooks-snapmaker-u1.sh"

setup() {
    load helpers

    export HELIX_GUI_CONFIG="$BATS_TEST_TMPDIR/gui_config.json"
    export HELIX_DROPBEAR_INIT="$BATS_TEST_TMPDIR/S50dropbear"
    export DROPBEAR_LOG="$BATS_TEST_TMPDIR/dropbear_calls.log"

    mkdir -p "$BATS_TEST_TMPDIR/bin"
    export PATH="$BATS_TEST_TMPDIR/bin:$PATH"
    mock_pidof_dropbear ""

    # No waiting for a dropbear the stubs never start.
    export HELIX_ROOT_SSH_WAIT=0
    export LOGGER_LOG="$BATS_TEST_TMPDIR/logger.log"
    cat > "$BATS_TEST_TMPDIR/bin/logger" <<'STUB'
#!/bin/sh
echo "$*" >> "$LOGGER_LOG"
STUB
    chmod +x "$BATS_TEST_TMPDIR/bin/logger"
}

# Stub pidof that reports dropbear running once a start left $1 behind.
mock_pidof_dropbear_after_start() {
    cat > "$BATS_TEST_TMPDIR/bin/pidof" <<STUB
#!/bin/sh
if [ "\$1" = dropbear ] && [ -e "$1" ]; then
    echo 4242
    exit 0
fi
exit 1
STUB
    chmod +x "$BATS_TEST_TMPDIR/bin/pidof"
}

# Stub pidof: prints PIDS for `pidof dropbear` (empty = not running).
mock_pidof_dropbear() {
    local pids="$1"
    cat > "$BATS_TEST_TMPDIR/bin/pidof" <<EOF
#!/bin/sh
if [ "\$1" = dropbear ] && [ -n "$pids" ]; then
    echo "$pids"
    exit 0
fi
exit 1
EOF
    chmod +x "$BATS_TEST_TMPDIR/bin/pidof"
}

# Stock S50dropbear: the retail gate that only `--force` bypasses. Records
# every invocation's arguments instead of starting anything.
seed_stock_dropbear() {
    cat > "$HELIX_DROPBEAR_INIT" <<EOF
#!/bin/sh
echo "\$*" >> "$DROPBEAR_LOG"
if [ "\$2" != "--force" ] ; then
	[ x"\$(custom_misc vertype 2>/dev/null)" = x"dbg" ] || exit 0
fi
exit 0
EOF
    chmod +x "$HELIX_DROPBEAR_INIT"
}

# PAXX S50dropbear: the --force gate commented out, SSH decided by
# extended2.cfg's `ssh:` key inside start().
seed_paxx_dropbear() {
    cat > "$HELIX_DROPBEAR_INIT" <<EOF
#!/bin/sh
echo "\$*" >> "$DROPBEAR_LOG"
# if [ "\$2" != "--force" ] ; then
# 	[ x"\$(custom_misc vertype 2>/dev/null)" = x"dbg" ] || exit 0
# fi
exit 0
EOF
    chmod +x "$HELIX_DROPBEAR_INIT"
}

# gui_config.json as the stock UI writes it (cJSON_Print, tab-indented).
seed_gui_config() {
    local open_root="$1"
    printf '{\n\t"system":\t{\n\t\t"guide_pass":\t1,\n\t\t"language":\t"en",\n\t\t"wifi_opened":\t1,\n\t\t"open_root":\t%s,\n\t\t"top_cover_guide":\t1\n\t},\n\t"calibration":\t{\n\t\t"offset_pass":\t1\n\t}\n}\n' \
        "$open_root" > "$HELIX_GUI_CONFIG"
}

run_ensure_root_ssh() {
    ( . "$HOOK"; ensure_root_ssh )
}

# The hook starts a stock (--force gated) dropbear only when the screen's Root
# Access setting is on; a PAXX script has no gate and follows its own setting.
@test "u1 root ssh: S50dropbear is started only for a gated script, Root Access on and dropbear down" {
    local name script json pid want got
    while IFS='|' read -r name script json pid want; do
        rm -f "$HELIX_DROPBEAR_INIT" "$HELIX_GUI_CONFIG" "$DROPBEAR_LOG"
        [ -z "$script" ] || "seed_${script}_dropbear"
        [ -z "$json" ] || printf '%s' "$json" > "$HELIX_GUI_CONFIG"
        mock_pidof_dropbear "$pid"
        run run_ensure_root_ssh
        got=$(cat "$DROPBEAR_LOG" 2>/dev/null || true)
        [ "$status" -eq 0 ] && [ "$got" = "$want" ] || { echo "row: $name: status $status, called '$got'"; return 1; }
    done <<'ROWS'
Root Access on|stock|{"system":{"guide_pass":1,"open_root":1,"top_cover_guide":1}}||start --force
compact true|stock|{"system":{"guide_pass":1,"open_root":true}}||start --force
spaced 1|stock|{ "system" : { "open_root" : 1 } }||start --force
off 0|stock|{"system":{"open_root":0}}||
false|stock|{"system":{"open_root":false}}||
key absent|stock|{"system":{"guide_pass":1,"close_open_root":1}}||
no gui_config.json|stock|||
already running|stock|{"system":{"open_root":1}}|1234|
PAXX script|paxx|{"system":{"open_root":1}}||
no S50dropbear||{"system":{"open_root":1}}||
ROWS
}

@test "u1 root ssh: platform_pre_start runs ensure_root_ssh" {
    seed_stock_dropbear
    seed_gui_config 1

    # Neutralize the other pre_start duties so only the SSH step is observed.
    run bash -c '
        . "'"$HOOK"'"
        ensure_lmd_running() { :; }
        ensure_wifi_associated() { :; }
        start_remote_screen() { :; }
        platform_pre_start
    '
    [ "$status" -eq 0 ]
    [ "$(cat "$DROPBEAR_LOG")" = "start --force" ]
}

# --- A start that leaves no dropbear is reported, not swallowed --------------

@test "u1 root ssh: start --force leaves no dropbear -> syslog error, stderr, app flag" {
    seed_stock_dropbear
    seed_gui_config 1

    run bash -c '. "'"$HOOK"'"; ensure_root_ssh; echo "flag=${HELIX_U1_ROOT_SSH_DOWN:-}"'
    [ "$status" -eq 0 ]
    [ "$(cat "$DROPBEAR_LOG")" = "start --force" ]
    contains "flag=1" "$output"
    contains "ERROR: Root Access is on but SSH (dropbear) did not start" "$output"
    [ -f "$LOGGER_LOG" ] || fail "nothing sent to syslog"
    contains "-p user.err -t helixscreen" "$(cat "$LOGGER_LOG")"
}

@test "u1 root ssh: start --force brings dropbear up -> no error, no app flag" {
    seed_gui_config 1
    cat > "$HELIX_DROPBEAR_INIT" <<STUB
#!/bin/sh
if [ "\$2" != "--force" ] ; then
	[ x"\$(custom_misc vertype 2>/dev/null)" = x"dbg" ] || exit 0
fi
touch "$BATS_TEST_TMPDIR/dropbear.up"
STUB
    chmod +x "$HELIX_DROPBEAR_INIT"
    mock_pidof_dropbear_after_start "$BATS_TEST_TMPDIR/dropbear.up"

    run bash -c '. "'"$HOOK"'"; ensure_root_ssh; echo "flag=${HELIX_U1_ROOT_SSH_DOWN:-}"'
    [ "$status" -eq 0 ]
    [ -e "$BATS_TEST_TMPDIR/dropbear.up" ]
    contains "flag=" "$output"
    lacks "flag=1" "$output"
    lacks "ERROR" "$output"
    [ ! -e "$LOGGER_LOG" ]
}


# Stock 2.1.x gates the whole script, above its own start and stop functions.
@test "u1 root ssh: the stock 2.1.x S50dropbear gate is recognized, and the setting is read" {
    printf '%s\n' 'if [ "$2" != "--force" ] ; then' \
        '	[ x"$(custom_misc vertype 2>/dev/null)" = x"dbg" ] || exit 0' 'fi' \
        'test -r /etc/default/dropbear && . /etc/default/dropbear' \
        'start() {' '	start-stop-daemon -S -q -p /var/run/dropbear.pid --exec /usr/sbin/dropbear -- -R' '}' \
        > "$HELIX_DROPBEAR_INIT"
    chmod +x "$HELIX_DROPBEAR_INIT"
    mock_pidof_dropbear 812
    local root want
    while IFS='|' read -r root want; do
        rm -f "$HELIX_GUI_CONFIG"
        [ -z "$root" ] || seed_gui_config "$root"
        run bash -c '. "$1"; u1_root_ssh_state' bash "$HOOK"
        [ "$output" = "$want" ] || { echo "row: open_root=$root: $output"; return 1; }
    done <<'ROWS'
1|ok
0|off
|no_config
ROWS
}

@test "u1 root ssh: an inherited SSH-down value never stands in for this run's check" {
    seed_stock_dropbear
    seed_gui_config 1

    # SSH down now: a stale 0 must not mask it.
    run bash -c 'export HELIX_U1_ROOT_SSH_DOWN=0; . "'"$HOOK"'"; ensure_root_ssh; echo "flag=${HELIX_U1_ROOT_SSH_DOWN:-}"'
    [ "$status" -eq 0 ]
    contains "flag=1" "$output"

    # SSH up now: a stale 1 must not raise a false warning.
    mock_pidof_dropbear 812
    run bash -c 'export HELIX_U1_ROOT_SSH_DOWN=1; . "'"$HOOK"'"; ensure_root_ssh; echo "flag=${HELIX_U1_ROOT_SSH_DOWN:-}"'
    [ "$status" -eq 0 ]
    contains "flag=" "$output"
    lacks "flag=1" "$output"
}
