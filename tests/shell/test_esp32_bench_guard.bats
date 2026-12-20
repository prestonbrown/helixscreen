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

# Runs the guard over a configuration: each argument is one CMake set() line's body. A release
# configuration as the app's sdkconfig.cmake writes it comes first, so an argument overrides it.
guard() {
    {
        echo 'set(CONFIG_HELIX_ASSET_CHECK "y")'
        echo 'set(CONFIG_HELIX_OTA_MIRROR_URL "http://dl.helixscreen.org")'
        echo 'set(CONFIG_HELIX_OTA_TEST_PUBKEY "")'
        echo 'set(CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM "")'
        for line in "$@"; do echo "set($line)"; done
        echo "include(\"$GUARD\")"
        echo 'helix_refuse_bench_settings("the app")'
    } > "$TEST_DIR/run.cmake"
    run cmake -P "$TEST_DIR/run.cmake"
}

@test "a release configuration passes" {
    guard
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a release build that trusts a test key refuses" {
    guard 'CONFIG_HELIX_OTA_TEST_PUBKEY "RWQtestkey"'
    [ "$status" -ne 0 ] || fail "accepted a test key"
    [[ "$output" == *"CONFIG_HELIX_OTA_TEST_PUBKEY"* ]] || fail "$output"
}

@test "a release build pointed at a bench mirror refuses" {
    guard 'CONFIG_HELIX_OTA_MIRROR_URL "http://192.168.1.42:8080"'
    [ "$status" -ne 0 ] || fail "accepted a bench mirror"
    [[ "$output" == *"CONFIG_HELIX_OTA_MIRROR_URL"* ]] || fail "$output"
}

@test "a release build that aborts before the confirm refuses" {
    guard 'CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM "y"'
    [ "$status" -ne 0 ] || fail "accepted the abort before confirm"
    [[ "$output" == *"CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM"* ]] || fail "$output"
}

@test "an asset check turned off refuses, and the recovery app has none to turn off" {
    guard 'CONFIG_HELIX_ASSET_CHECK ""'
    [ "$status" -ne 0 ] || fail "accepted the asset check off"
    [[ "$output" == *"CONFIG_HELIX_ASSET_CHECK=n"* ]] || fail "$output"

    # The recovery app's configuration defines no asset check at all.
    sed -i '/CONFIG_HELIX_ASSET_CHECK/d' "$TEST_DIR/run.cmake"
    run cmake -P "$TEST_DIR/run.cmake"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "an overlay named in the environment refuses" {
    guard
    HELIX_SDKCONFIG_OVERLAY=x run cmake -P "$TEST_DIR/run.cmake"
    [ "$status" -ne 0 ] || fail "accepted an overlay"
    [[ "$output" == *"HELIX_SDKCONFIG_OVERLAY"* ]] || fail "$output"
}

@test "a bench version in the environment refuses, and an empty one passes" {
    guard
    HELIX_BENCH_VERSION=1.2.0-alpha.13 run cmake -P "$TEST_DIR/run.cmake"
    [ "$status" -ne 0 ] || fail "accepted a bench version"
    [[ "$output" == *"HELIX_BENCH_VERSION"* ]] || fail "$output"

    HELIX_BENCH_VERSION= run cmake -P "$TEST_DIR/run.cmake"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a recovery image named in the environment refuses" {
    guard
    HELIX_RECOVERY_BIN=/tmp/bench/helixscreen_recovery.bin run cmake -P "$TEST_DIR/run.cmake"
    [ "$status" -ne 0 ] || fail "accepted a recovery image from outside the build"
    [[ "$output" == *"HELIX_RECOVERY_BIN"* ]] || fail "$output"
}
