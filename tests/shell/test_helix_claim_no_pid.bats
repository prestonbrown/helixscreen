#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A claim no process owns (take --no-pid): taken for a caller on another machine, whose pids
# mean nothing here, and released only by hand.

load helpers

CLAIM="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)/scripts/helix-claim"

setup() {
    export HELIX_CLAIM_DIR="$BATS_TEST_TMPDIR/claims"
    mkdir -p "$HELIX_CLAIM_DIR"
}

@test "a pid-less claim stays LIVE after its taker exits, refuses a second take, and releases only with --force" {
    run "$CLAIM" take device:rig lab-smoke --no-pid --note "nightly"
    [ "$status" -eq 0 ]
    contains "CLAIMED device:rig (pid none)" "$output"
    [ "$(jq -r '.pid, .pid_start, .owner_kind' "$HELIX_CLAIM_DIR"/*.json | paste -sd, -)" = ",,none" ]
    run "$CLAIM" check device:rig
    [ "$status" -eq 1 ]
    contains "LIVE" "$output"
    run "$CLAIM" take device:rig lab-smoke --no-pid
    [ "$status" -eq 1 ]
    contains "REFUSED: already claimed" "$output"
    # Nothing else stops any session dropping it, so a plain release is refused, naming the note.
    run "$CLAIM" release device:rig
    [ "$status" -eq 1 ]
    contains "REFUSED: a claim no process owns (note: nightly)" "$output"
    [ -n "$(ls "$HELIX_CLAIM_DIR")" ]
    # An empty owner would match every such claim.
    run "$CLAIM" release-if-owned-by "" device:rig
    [ "$status" -ne 0 ]
    [ -n "$(ls "$HELIX_CLAIM_DIR")" ]
    run "$CLAIM" release device:rig --force
    [ "$status" -eq 0 ]
    run "$CLAIM" check device:rig
    contains "FREE" "$output"
}

@test "--no-pid with a pid is a usage error, and a pid-owned claim still goes STALE with its owner" {
    run "$CLAIM" take device:rig lab-smoke --no-pid --pid 1
    [ "$status" -ne 0 ]
    contains "--no-pid takes no --pid or --session" "$output"
    [ -z "$(ls "$HELIX_CLAIM_DIR")" ]

    sleep 60 &
    owner=$!
    run "$CLAIM" take device:rig lab-smoke --pid "$owner"
    [ "$status" -eq 0 ]
    [ "$(jq -r .pid "$HELIX_CLAIM_DIR"/*.json)" = "$owner" ]
    kill "$owner"; wait "$owner" 2>/dev/null || true
    run "$CLAIM" check device:rig
    contains "STALE" "$output"
}
