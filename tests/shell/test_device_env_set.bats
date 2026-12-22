#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/device-env-set-remote.sh — the half of device-env-set.sh that runs ON
# a printer. It edits a live device's helixscreen.env, which the deploy tars
# deliberately never overwrite, so every failure mode here is one that damages
# config a redeploy will not repair.

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ENVSET="$PWD/scripts/device-env-set-remote.sh"
    WORK="$BATS_TEST_TMPDIR/dev"
    mkdir -p "$WORK"
}

# The launcher refuses a group-writable env file, so a permissive umask must not
# decide the mode of a file the deploy creates.
@test "creates a missing env file with the key at 0644 under a loose umask" {
    run sh -c 'umask 0002; exec sh "$1" "$2" "$3" "$4"' \
        sh "$ENVSET" "$WORK/config/helixscreen.env" HELIX_REMOTE_CONTROL 1
    [ "$status" -eq 0 ]
    [ "$(grep -c '^HELIX_REMOTE_CONTROL=1$' "$WORK/config/helixscreen.env")" -eq 1 ]
    [ "$(stat -c '%a' "$WORK/config/helixscreen.env")" = "644" ]
}

# The mode pin runs before the no-op exit, so a deploy heals a mode an update
# landed even when the key needs no change.
@test "a key that already holds the value changes nothing but a group-writable mode" {
    printf 'HELIX_REMOTE_CONTROL=1\n' > "$WORK/a.env"
    chmod 664 "$WORK/a.env"
    run sh "$ENVSET" "$WORK/a.env" HELIX_REMOTE_CONTROL 1
    [ "$status" -eq 0 ]
    contains "already set" "$output"
    [ ! -f "$WORK/a.env.helix-bak" ]
    [ "$(cat "$WORK/a.env")" = "HELIX_REMOTE_CONTROL=1" ]
    [ "$(stat -c '%a' "$WORK/a.env")" = "644" ]
}

# The stock template ships disabled entries, and appending beside one would leave
# two definitions.
@test "edits a commented or differing key in place, leaving keys that share its prefix" {
    require_gnu_sed
    printf '#HELIX_REMOTE_CONTROL=0\nHELIX_LOG_LEVEL=info\nHELIX_REMOTE_CONTROL_EXTRA=keep\n' > "$WORK/b.env"
    run sh "$ENVSET" "$WORK/b.env" HELIX_REMOTE_CONTROL 1
    [ "$status" -eq 0 ]
    run sh "$ENVSET" "$WORK/b.env" HELIX_LOG_LEVEL debug
    [ "$status" -eq 0 ]
    [ "$(cat "$WORK/b.env")" = "$(printf 'HELIX_REMOTE_CONTROL=1\nHELIX_LOG_LEVEL=debug\nHELIX_REMOTE_CONTROL_EXTRA=keep')" ]
}

@test "edits through a symlink without replacing it" {
    require_gnu_sed
    # The Snapmaker U1 install points the in-tree env file at
    # /oem/printer_data/config/helixscreen/helixscreen.env. `sed -i` on a
    # symlink writes a REGULAR FILE over the link, detaching the device from
    # its real config while appearing to succeed.
    mkdir -p "$WORK/real"
    # The key must ALREADY be present: appending with >> follows a symlink
    # harmlessly, so only the sed -i branch exercises the hazard.
    printf 'HELIX_NICE=5\n#HELIX_REMOTE_CONTROL=0\n' > "$WORK/real/helixscreen.env"
    ln -s "$WORK/real/helixscreen.env" "$WORK/link.env"
    run sh "$ENVSET" "$WORK/link.env" HELIX_REMOTE_CONTROL 1
    [ "$status" -eq 0 ]
    [ -L "$WORK/link.env" ]
    run grep -c '^HELIX_REMOTE_CONTROL=1$' "$WORK/real/helixscreen.env"
    [ "$output" -eq 1 ]
    # The backup belongs beside the real file, not beside the link.
    [ -f "$WORK/real/helixscreen.env.helix-bak" ]
    [ ! -e "$WORK/link.env.helix-bak" ]
}

@test "backs the file up once, keeping the pristine original" {
    printf 'HELIX_NICE=5\n' > "$WORK/d.env"
    run sh "$ENVSET" "$WORK/d.env" HELIX_REMOTE_CONTROL 1
    [ "$status" -eq 0 ]
    run cat "$WORK/d.env.helix-bak"
    [ "$output" = "HELIX_NICE=5" ]
    # A second, different edit must NOT re-copy: that would overwrite the
    # pristine backup with an already-modified file.
    run sh "$ENVSET" "$WORK/d.env" HELIX_LOG_LEVEL debug
    [ "$status" -eq 0 ]
    run cat "$WORK/d.env.helix-bak"
    [ "$output" = "HELIX_NICE=5" ]
}

@test "expands a leading tilde instead of making a directory named ~" {
    # PI_DEPLOY_DIR is `~/helixscreen`, and the path reaches the device as a
    # positional parameter, where the shell never expands a tilde. Unhandled,
    # this writes into a literal "~" directory and reports success while the
    # real env file stays untouched.
    fake="$BATS_TEST_TMPDIR/home"
    mkdir -p "$fake"
    run env HOME="$fake" sh "$ENVSET" '~/helixscreen/config/helixscreen.env' \
        HELIX_REMOTE_CONTROL 1
    [ "$status" -eq 0 ]
    [ ! -e "$fake/~" ]
    run grep -c '^HELIX_REMOTE_CONTROL=1$' "$fake/helixscreen/config/helixscreen.env"
    [ "$output" -eq 1 ]
}

