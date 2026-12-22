#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for the per-printer settings.json seed mechanism (GitHub #986).
# Exercises seed_settings_for_printer() in printer_seed.sh:
#   - the seed source is the runtime preset assets/config/presets/<id>.json
#     (single source of truth)
#   - ONLY the install-critical device-level blocks are baked into settings.json:
#     the top-level "input" block (touch calibration) and the top-level
#     "display" block (e.g. rotate). The preset's "printer" block is NOT seeded,
#     and the top-level "preset" key is NOT written (the app's PrinterDetector
#     applies the FULL preset once Moonraker connects; pre-setting "preset" would
#     make it SKIP that apply).
#   - nested "_"-prefixed provenance keys are stripped from the seeded subset
#   - existing user keys win over the seeded values (preset is lower prio)
#   - a missing preset is a graceful no-op
#   - graceful skip when python3 is unavailable
#   - recording the seed action to a state file for uninstall awareness
#
# Also exercises detect_printer_model() conservatism (no false positives).
#
# Independent of the shipped preset contents: writes preset-shaped JSON into a
# temp HELIX_PRESET_DIR. (The wiring test deliberately uses the real preset.)

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Temporary install directory + a fake preset dir we control.
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    mkdir -p "$INSTALL_DIR/config"
    export SETTINGS_FILE="$INSTALL_DIR/config/settings.json"
    export SEED_STATE_FILE="$INSTALL_DIR/config/.seeded_settings"

    # Point the module at a test-controlled preset directory so we are not
    # coupled to the shipped assets/config/presets/*.json contents.
    export HELIX_PRESET_DIR="$BATS_TEST_TMPDIR/presets"
    mkdir -p "$HELIX_PRESET_DIR"

    SUDO=""
    export SUDO

    # The rolling-backup tiers seed_update_channel also writes; never the host's.
    export HELIX_STATE_VAR_LIB="$BATS_TEST_TMPDIR/var/lib/helixscreen"
    export HELIX_STATE_ROOT_HOME="$BATS_TEST_TMPDIR/root/.helixscreen"
    export KLIPPER_HOME="$BATS_TEST_TMPDIR/home/pi"

    unset _HELIX_PRINTER_SEED_SOURCED
    # printer_seed.sh uses file_sudo() from common.sh
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh" 2>/dev/null || true
    . "$WORKTREE_ROOT/scripts/lib/installer/printer_seed.sh"
}

# Write a preset for a given id into the test preset dir.
write_preset() {
    local id="$1" body="$2"
    printf '%s\n' "$body" > "$HELIX_PRESET_DIR/${id}.json"
}

# The printer block, the preset id and _ comment keys are the preset's own and
# never reach the user's settings.
@test "seed merges only the input and display blocks of a preset, and records the id" {
    local name start preset want got
    while IFS='|' read -r name start preset want; do
        rm -f "$SETTINGS_FILE" "$SEED_STATE_FILE"
        [ -z "$start" ] || echo "$start" > "$SETTINGS_FILE"
        write_preset "demo" "$preset"
        run seed_settings_for_printer "demo"
        [ "$status" -eq 0 ] || { echo "row: $name: $output"; return 1; }
        got=$(python3 -c 'import json,sys;print(json.dumps(json.load(open(sys.argv[1])),sort_keys=True,separators=(",",":")))' "$SETTINGS_FILE")
        [ "$got" = "$want" ] || { echo "row: $name: $got"; return 1; }
        grep -q demo "$SEED_STATE_FILE" || { echo "row: $name: id not recorded"; return 1; }
    done <<'ROWS'
full preset||{"preset":"demo","_todo_986_comment":"x","input":{"calibration":{"_comment":"y","valid":true,"a":1.66,"e":1.76}},"display":{"rotate":270,"rotation_probed":true},"printer":{"heaters":{"bed":"heater_bed"},"leds":{"selected_strips":["x"]}}}|{"display":{"rotate":270,"rotation_probed":true},"input":{"calibration":{"a":1.66,"e":1.76,"valid":true}}}
empty settings.json|{}|{"input":{"calibration":{"valid":true}},"display":{"rotate":90}}|{"display":{"rotate":90},"input":{"calibration":{"valid":true}}}
input only||{"input":{"calibration":{"valid":true}}}|{"input":{"calibration":{"valid":true}}}
display only||{"display":{"rotate":180}}|{"display":{"rotate":180}}
ROWS
}

@test "seed: existing user values win over the preset (input + display)" {
    # User already calibrated and chose a rotation; the seed must NOT clobber.
    printf '%s\n' '{"input":{"calibration":{"valid":true,"a":9.99}},"display":{"rotate":90},"foo":"bar"}' > "$SETTINGS_FILE"
    write_preset "demo" '{"input":{"calibration":{"valid":true,"a":1.66,"c":0.0}},"display":{"rotate":270,"rotation_probed":true}}'

    run seed_settings_for_printer "demo"
    [ "$status" -eq 0 ]

    # Existing a=9.99 preserved; existing rotate=90 preserved; existing foo
    # preserved; new keys (c, rotation_probed) added.
    python3 -c "import json;d=json.load(open('$SETTINGS_FILE'));assert d['input']['calibration']['a']==9.99, d;assert d['display']['rotate']==90, d;assert d['foo']=='bar';assert d['input']['calibration']['c']==0.0;assert d['display']['rotation_probed'] is True"
}

@test "seed: missing preset is a graceful no-op success" {
    printf '%s\n' '{"foo":"bar"}' > "$SETTINGS_FILE"

    run seed_settings_for_printer "no_such_printer"
    [ "$status" -eq 0 ]

    # settings.json untouched.
    python3 -c "import json;d=json.load(open('$SETTINGS_FILE'));assert d=={'foo':'bar'}, d"
    # Nothing recorded.
    [ ! -f "$SEED_STATE_FILE" ] || ! grep -q "no_such_printer" "$SEED_STATE_FILE"
}

@test "seed: python3 absent path skips gracefully (no failure)" {
    write_preset "demo" '{"input":{"calibration":{"valid":true}},"display":{"rotate":0}}'

    # Shadow python3 by pointing PATH at an empty dir so the module's
    # `command -v python3` lookup misses. Save/restore PATH around the call.
    local empty_bin="$BATS_TEST_TMPDIR/empty_bin"
    mkdir -p "$empty_bin"
    local saved_path="$PATH"
    PATH="$empty_bin"
    run seed_settings_for_printer "demo"
    PATH="$saved_path"
    [ "$status" -eq 0 ]
    # settings.json must not have been created by the skipped merge.
    [ ! -f "$SETTINGS_FILE" ]
}

# --- seed_update_channel() ---
#
# A channel the installer derived from a prerelease version has to reach the
# app as /update/channel, or its updater offers stable while Moonraker follows
# beta. A channel already in settings.json is the user's and is never replaced.

json_get() {
    python3 -c 'import json,sys; d=json.load(open(sys.argv[1]))
for k in sys.argv[2].split("/"): d=d[k]
print(d)' "$1" "$2"
}

@test "seed_update_channel adds a version-derived beta channel, keeping the other settings" {
    _R2_CHANNEL_TO_SEED=yes
    seed_update_channel
    [ "$(json_get "$SETTINGS_FILE" update/channel)" = "1" ]
    printf '{"config_version": 9, "update": {"auto": true}, "language": "de"}\n' > "$SETTINGS_FILE"
    seed_update_channel
    [ "$(json_get "$SETTINGS_FILE" update/channel)" = "1" ]
    [ "$(json_get "$SETTINGS_FILE" update/auto)" = "True" ]
    [ "$(json_get "$SETTINGS_FILE" language)" = "de" ]
    [ "$(json_get "$SETTINGS_FILE" config_version)" = "9" ]
}

@test "seed_update_channel never replaces a channel that settings or a backup already names" {
    local file
    mkdir -p "$HELIX_STATE_VAR_LIB"
    for file in "$SETTINGS_FILE" "$HELIX_STATE_VAR_LIB/settings.json.backup"; do
        rm -f "$SETTINGS_FILE"
        printf '{"config_version": 27, "update": {"channel": 2}}\n' > "$file"
        _R2_CHANNEL_TO_SEED=yes
        seed_update_channel
        [ "$(json_get "$file" update/channel)" = "2" ] || { echo "row: $file: replaced"; return 1; }
    done
}

@test "seed_update_channel fills surviving current and legacy backups too" {
    local name channel var="$HELIX_STATE_VAR_LIB" home="$KLIPPER_HOME/.helixscreen"
    for name in settings helixconfig; do
        echo "row: $name"
        rm -rf "$var" "$home" "$SETTINGS_FILE"
        mkdir -p "$var" "$home"
        printf '{"config_version": 8, "language": "de"}\n' > "$var/$name.json.backup"
        channel=''
        [ "$name" = settings ] || channel=', "update": {"channel": 0}'
        printf '{"config_version": 7%s}\n' "$channel" > "$home/$name.json.backup"
        _R2_CHANNEL_TO_SEED=yes
        seed_update_channel
        [ "$(json_get "$var/$name.json.backup" update/channel)" = "1" ] || { echo "row: $name: not seeded"; return 1; }
        [ "$(json_get "$var/$name.json.backup" language)" = "de" ]
        [ "$(json_get "$home/$name.json.backup" update/channel)" = "$([ -z "$channel" ] && echo 1 || echo 0)" ] ||
            { echo "row: $name: second backup"; return 1; }
        [ ! -e "$HELIX_STATE_ROOT_HOME/$name.json.backup" ]
    done
}

@test "config_backup_names: matches every backup file Config::init restores from" {
    # Each accessor config_backup_search_paths lists, resolved to the file name
    # app_constants.h gives it.
    local fn app_names=""
    for fn in $(sed -n '/config_backup_search_paths() {/,/^}/p' "$WORKTREE_ROOT/src/settings/config.cpp" |
                grep -oE '[a-z_]+_backup_[a-z]+\(\)' | tr -d '()'); do
        app_names="$app_names $(grep -A1 "std::string ${fn}()" "$WORKTREE_ROOT/include/app_constants.h" |
                                 grep -oE '"/[^"]+"' | tr -d '"/')"
    done
    [ -n "$app_names" ]
    [ "$(printf '%s\n' $app_names | sort -u)" = "$(config_backup_names | sort -u)" ]
}

@test "a symlinked settings.json keeps its link and is renamed into place beside its target" {
    local pd="$BATS_TEST_TMPDIR/printer_data/config/helixscreen" log="$BATS_TEST_TMPDIR/mv.log" src dst
    mkdir -p "$pd"
    printf '{"config_version": 9}\n' > "$pd/settings.json"
    ln -s "$pd/settings.json" "$SETTINGS_FILE"
    mv() { printf '%s|%s\n' "$1" "$2" >> "$BATS_TEST_TMPDIR/mv.log"; command mv "$@"; }
    _R2_CHANNEL_TO_SEED=yes
    seed_update_channel
    unset -f mv
    [ -L "$SETTINGS_FILE" ] || fail "symlink replaced"
    [ "$(json_get "$pd/settings.json" update/channel)" = "1" ]
    IFS='|' read -r src dst < "$log" || fail "not renamed into place"
    [ "$dst" = "$pd/settings.json" ] && [ "$(dirname "$src")" = "$pd" ] || fail "renamed $src onto $dst"
    [ "$(ls -A "$INSTALL_DIR/config")" = settings.json ] || fail "left: $(ls -A "$INSTALL_DIR/config")"
}

@test "merge_settings_defaults: the rewritten settings.json keeps the original's mode" {
    # The rename puts a new inode in place; a root-run install with umask 027
    # would otherwise leave a file the app's user cannot read.
    printf '{"config_version": 9}\n' > "$SETTINGS_FILE"
    chmod 0604 "$SETTINGS_FILE"

    merge_settings_defaults '{"update": {"channel": 1}}'

    [ "$(stat -c %a "$SETTINGS_FILE")" = "604" ] || fail "mode is now $(stat -c %a "$SETTINGS_FILE")"
    grep -q '"channel": 1' "$SETTINGS_FILE"
}

@test "merge_settings_defaults: leaves an unparseable settings.json alone" {
    # Config::init preserves a corrupt file as .corrupt and recovers from the
    # rolling backup; replacing it with the fragment would skip that recovery.
    printf '{"config_version": 9, "language": "de",\n' > "$SETTINGS_FILE"
    cp "$SETTINGS_FILE" "$BATS_TEST_TMPDIR/before"

    run merge_settings_defaults '{"update": {"channel": 1}}'

    [ "$status" -ne 0 ]
    cmp -s "$SETTINGS_FILE" "$BATS_TEST_TMPDIR/before" || fail "corrupt settings.json was rewritten"
}

@test "seed_update_channel: no-op when the channel did not come from the version" {
    unset _R2_CHANNEL_TO_SEED
    seed_update_channel
    [ ! -e "$SETTINGS_FILE" ]
}

# --- detect_printer_model() conservatism (stubbed detection, no false positives) ---

@test "detect: returns empty on a plain non-matching environment" {
    # No mksclient, generic hostname → must not misfire to sovol_sv06_ace.
    local empty_bin="$BATS_TEST_TMPDIR/det_empty"
    mkdir -p "$empty_bin"
    local saved_path="$PATH"
    PATH="$empty_bin"
    HELIX_FAKE_HOSTNAME="raspberrypi" run detect_printer_model
    PATH="$saved_path"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

# --- detect_printer_via_moonraker() default binary path ---

@test "detect via moonraker: runs the installed bin/helix-screen by default" {
    unset HELIX_SCREEN_BIN
    mkdir -p "$INSTALL_DIR/bin"
    printf '#!/bin/sh\necho %s\n' "'{\"preset\":\"k1c\"}'" > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
    run detect_printer_via_moonraker
    [ "$status" -eq 0 ]
    [ "$output" = '{"preset":"k1c"}' ]
}
