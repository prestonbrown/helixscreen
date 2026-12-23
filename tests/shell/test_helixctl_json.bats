#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# CLI-level smoke coverage for `helix-screen ctl --json`.

bats_require_minimum_version 1.5.0

BIN="./build/bin/helix-screen"

setup_file() {
    # CI checks out without submodules and never builds: skip without a binary.
    load helpers
    require_app "$BIN"

    export SOCK="${BATS_FILE_TMPDIR}/helix-ctl.sock"
    export APP_LOG="${BATS_FILE_TMPDIR}/app.log"
    # Private config dir: the single-instance lock lives there.
    export HELIX_CONFIG_DIR="${BATS_FILE_TMPDIR}/config"
    mkdir -p "$HELIX_CONFIG_DIR"
    # No window on a developer desktop.
    if [ -z "$SDL_VIDEODRIVER" ]; then
        export SDL_VIDEODRIVER=dummy
    fi
    "$BIN" --test --skip-wizard --skip-splash --remote --remote-socket "$SOCK" \
        >"$APP_LOG" 2>&1 &
    echo $! >"${BATS_FILE_TMPDIR}/app.pid"
    for _ in $(seq 1 100); do
        [ -S "$SOCK" ] && "$BIN" ctl -s "$SOCK" ping >/dev/null 2>&1 && return 0
        sleep 0.2
    done
    echo "app never became responsive; log:" >&2
    tail -20 "$APP_LOG" >&2
    kill "$(cat "${BATS_FILE_TMPDIR}/app.pid")" 2>/dev/null || true
    return 1
}

teardown_file() {
    "$BIN" ctl -s "$SOCK" shutdown >/dev/null 2>&1 || true
    local pid
    pid=$(cat "${BATS_FILE_TMPDIR}/app.pid" 2>/dev/null) || return 0
    for _ in $(seq 1 25); do
        kill -0 "$pid" 2>/dev/null || return 0
        sleep 0.2
    done
    kill "$pid" 2>/dev/null || true
}

@test "--json prints an object result as one parseable line, and an error as JSON on stderr" {
    run "$BIN" ctl -s "$SOCK" --json current
    [ "$status" -eq 0 ]
    [ "$(echo "$output" | wc -l)" -eq 1 ]
    echo "$output" | jq -e '.panel' >/dev/null

    run --separate-stderr "$BIN" ctl -s "$SOCK" --json get nonexistent_subject_xyz
    [ "$status" -ne 0 ]
    echo "$stderr" | jq -e '.message' >/dev/null
    [ -z "$output" ]
}
