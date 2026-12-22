#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for firmware/helixscreen-esp32/bench_guard.cmake: a release build of the app or the
# recovery app refuses every bench setting, the test signing key and the bench mirror first.

load helpers

GUARD="$PWD/firmware/helixscreen-esp32/bench_guard.cmake"

setup() {
    TEST_DIR="$(mktemp -d)"
    unset HELIX_SDKCONFIG_OVERLAY HELIX_BENCH_VERSION HELIX_RECOVERY_BIN
}

teardown() {
    rm -rf "$TEST_DIR"
}

# Runs the guard over a release configuration as the app's sdkconfig.cmake
# writes it, then the arguments: a CMake set() line's body overrides it, a
# NAME=value goes into the environment.
guard() {
    local arg envs=()
    {
        echo 'set(CONFIG_HELIX_ASSET_CHECK "y")'
        echo 'set(CONFIG_HELIX_OTA_MIRROR_URL "http://dl.helixscreen.org")'
        echo 'set(CONFIG_HELIX_OTA_TEST_PUBKEY "")'
        echo 'set(CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM "")'
        for arg in "$@"; do
            case "$arg" in
                CONFIG_*) echo "set($arg)" ;;
                *) envs+=("$arg") ;;
            esac
        done
        echo "include(\"$GUARD\")"
        echo 'helix_refuse_bench_settings("the app")'
    } > "$TEST_DIR/run.cmake"
    run env "${envs[@]}" cmake -P "$TEST_DIR/run.cmake"
}

@test "a release passes; each bench setting refuses it, by name" {
    local setting env names
    # CMake set() body | environment assignment | what the refusal names (empty: passes)
    while IFS='|' read -r setting env names; do
        guard ${setting:+"$setting"} ${env:+"$env"}
        if [ -z "$names" ]; then
            [ "$status" -eq 0 ] || fail "$setting $env refused: $output"
        else
            [ "$status" -ne 0 ] && [[ "$output" == *"$names"* ]] || fail "$setting $env: status $status: $output"
        fi
    done <<'EOF'
||
CONFIG_HELIX_OTA_TEST_PUBKEY "RWQtestkey"||CONFIG_HELIX_OTA_TEST_PUBKEY
CONFIG_HELIX_OTA_MIRROR_URL "http://192.168.1.42:8080"||CONFIG_HELIX_OTA_MIRROR_URL
CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM "y"||CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM
CONFIG_HELIX_ASSET_CHECK ""||CONFIG_HELIX_ASSET_CHECK=n
|HELIX_SDKCONFIG_OVERLAY=x|HELIX_SDKCONFIG_OVERLAY
|HELIX_BENCH_VERSION=1.2.0-alpha.13|HELIX_BENCH_VERSION
|HELIX_BENCH_VERSION=|
|HELIX_RECOVERY_BIN=/tmp/bench/helixscreen_recovery.bin|HELIX_RECOVERY_BIN
EOF
    # The recovery app's configuration defines no asset check at all.
    guard
    sed -i '/CONFIG_HELIX_ASSET_CHECK/d' "$TEST_DIR/run.cmake"
    run cmake -P "$TEST_DIR/run.cmake"
    [ "$status" -eq 0 ] || fail "$output"
}
