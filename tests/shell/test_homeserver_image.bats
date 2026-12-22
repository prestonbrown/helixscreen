#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Decision logic of scripts/ci/homeserver_image.sh, with docker replaced by a
# fake that records its calls. The dry run's web server is real, and the fake
# docker downloads from it the way the Dockerfile does. The real build, the
# container and the registry run in CI.

SCRIPT="scripts/ci/homeserver_image.sh"
NAME=helixscreen-smoke

# A container's /proc/net/tcp: a loopback listener on 5432, the screen server
# listening on every address at 7130, and a client connected to it.
TCP_LOOPBACK_ONLY='  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode
   0: 0100007F:1538 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 35057 1 0000000000000000 100 0 0 10 0
   1: 0100007F:1BDA 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 35060 1 0000000000000000 100 0 0 10 0'
TCP_LAN='  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode
   0: 0100007F:1538 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 35057 1 0000000000000000 100 0 0 10 0
   1: 00000000:1BDA 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 35060 1 0000000000000000 100 0 0 10 0
   2: 00000000:1BDA 0100007F:CB30 01 00000000:00000000 00:00000000 00000000   100        0 35100 1 0000000000000000 20 4 30 10 -1'
# The server's port with a client connection and a closed socket on it, and
# nothing listening.
TCP_NO_SERVER='  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode
   0: 0100007F:1538 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 35057 1 0000000000000000 100 0 0 10 0
   2: 00000000:1BDA 0100007F:CB30 01 00000000:00000000 00:00000000 00000000   100        0 35100 1 0000000000000000 20 4 30 10 -1
   3: 00000000:1BDA 00000000:0000 08 00000000:00000000 00:00000000 00000000   100        0 35101 1 0000000000000000 100 0 0 10 0'

# What docker/Dockerfile.homeserver seeds, and the same file with remote
# control left off.
SETTINGS_ON='{"active_printer_id":"p1","printers":{"p1":{"remote_screen":{"enabled":true,"control":true,"webcam":false}}}}'
SETTINGS_OFF='{"active_printer_id":"p1","printers":{"p1":{"remote_screen":{"enabled":true,"control":false,"webcam":false}}}}'

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    export HOMESERVER_SMOKE_TIMEOUT=3
    # The smoke's minute of waiting runs at once.
    mock_fake_clock
    CALLS="$BATS_TEST_TMPDIR/docker.calls"
    export DOCKER_CALLS="$CALLS"
    export SERVER_PID_FILE="$BATS_TEST_TMPDIR/server.pid"
    : > "$CALLS"
    : > "$SERVER_PID_FILE"
    export SMOKE_TCP="$BATS_TEST_TMPDIR/tcp"
    export SMOKE_SETTINGS="$BATS_TEST_TMPDIR/settings.json"
    printf '%s\n' "$TCP_LAN" > "$SMOKE_TCP"
    printf '%s\n' "$SETTINGS_ON" > "$SMOKE_SETTINGS"
}

# Assert that $2 has a line equal to $1.
has_line() {
    printf '%s\n' "$2" | grep -Fxq -- "$1" ||
        { printf 'expected a line:\n%s\nin:\n%s\n' "$1" "$2" >&2; return 1; }
}

fake_docker() {
    cat > "$BATS_TEST_TMPDIR/docker" << 'EOF'
#!/bin/sh
printf '%s\n' "$*" >> "$DOCKER_CALLS"
case "$1" in
    run) echo 0123456789ab ;;
    exec)
        case "$3" in
            curl) echo '{"ok":true}'; exit "${SMOKE_UP_RC:-0}" ;;
            cat)
                case "$4" in
                    /proc/net/tcp) cat "$SMOKE_TCP" ;;
                    /config/settings.json) cat "$SMOKE_SETTINGS" ;;
                esac
                ;;
        esac
        ;;
    logs) echo "fake container log" ;;
esac
EOF
    chmod +x "$BATS_TEST_TMPDIR/docker"
    export PATH="$BATS_TEST_TMPDIR:$PATH"
}

# tags

@test "tags: a stable release is pushed as its version, stable and latest" {
    run "$SCRIPT" tags 1.1.0 stable "stable"
    [ "$status" -eq 0 ]
    [ "$output" = "1.1.0
stable
latest" ]
}

@test "tags: a beta release is pushed as its version, beta and dev, never latest" {
    run "$SCRIPT" tags 1.2.0-beta.2 beta "beta dev"
    [ "$status" -eq 0 ]
    [ "$output" = "1.2.0-beta.2
beta
dev" ]
}

@test "tags: a dev release is pushed as its version and dev" {
    run "$SCRIPT" tags 1.2.0-alpha.5 dev "dev"
    [ "$status" -eq 0 ]
    [ "$output" = "1.2.0-alpha.5
dev" ]
}

# has-desktop

MANIFEST_ON='{"version":"1.2.0-beta.2","assets":{"x86-desktop":{"zip_url":"https://r.example.invalid/releases/v1.2.0-beta.2/helixscreen-x86-desktop.zip","zip_sha256":"86384a3bb2af7162bb250823454a34ae378a82592e4abd98b9e9d641a32a0681"}}}'
MANIFEST_OFF='{"version":"1.0.10","assets":{"pi":{"zip_url":"https://r.example.invalid/releases/v1.0.10/helixscreen-pi.zip"}}}'

@test "has-desktop: a manifest that already serves a later release is an error, never an image" {
    echo "$MANIFEST_ON" > "$BATS_TEST_TMPDIR/manifest.json"
    mock_command_script curl 'cat "$MANIFEST"'
    export MANIFEST="$BATS_TEST_TMPDIR/manifest.json"
    run "$SCRIPT" has-desktop https://r.example.invalid/beta/manifest.json 1.2.0-beta.1
    [ "$status" -eq 2 ]
    contains "serves version '1.2.0-beta.2', not 1.2.0-beta.1" "$output"
}

@test "has-desktop: a desktop package with no sha256 is an error, never an unchecked build" {
    echo '{"version":"1.2.0-beta.2","assets":{"x86-desktop":{"zip_url":"https://r.example.invalid/x.zip"}}}' \
        > "$BATS_TEST_TMPDIR/manifest.json"
    mock_command_script curl 'cat "$MANIFEST"'
    export MANIFEST="$BATS_TEST_TMPDIR/manifest.json"
    run "$SCRIPT" has-desktop https://r.example.invalid/beta/manifest.json 1.2.0-beta.2
    [ "$status" -eq 2 ]
    contains "with no sha256" "$output"
}

# channel-current

@test "channel-current: a channel that moved on to a later release refuses" {
    echo "$MANIFEST_ON" > "$BATS_TEST_TMPDIR/manifest.json"
    mock_command_script curl 'cat "$MANIFEST"'
    export MANIFEST="$BATS_TEST_TMPDIR/manifest.json"
    run "$SCRIPT" channel-current https://r.example.invalid/beta/manifest.json 1.2.0-beta.1
    [ "$status" -eq 2 ]
    contains "serves version '1.2.0-beta.2', not 1.2.0-beta.1" "$output"
}

# stage

# listen

write_tcp() { printf '%s\n' "$1" > "$BATS_TEST_TMPDIR/tcp"; }

# started

@test "started: remote control off in the settings the container wrote" {
    printf '%s\n' "$SETTINGS_OFF" > "$SMOKE_SETTINGS"
    run "$SCRIPT" started "$SMOKE_SETTINGS" "$SMOKE_TCP" 7130
    [ "$status" -eq 1 ]
    contains "screen sharing and remote control are not on" "$output"
}

@test "started: a server on loopback only" {
    printf '%s\n' "$TCP_LOOPBACK_ONLY" > "$SMOKE_TCP"
    run "$SCRIPT" started "$SMOKE_SETTINGS" "$SMOKE_TCP" 7130
    [ "$status" -eq 1 ]
    contains "does not listen on every address" "$output"
}

# smoke

@test "smoke: a container with no network and a printer address nothing answers, stopped afterwards" {
    fake_docker
    run "$SCRIPT" smoke img
    [ "$status" -eq 0 ]
    contains "ok: /info answered" "$output"
    [ "$(head -n 1 "$CALLS")" = "run -d --network none --name $NAME -e PRINTER_URL=127.0.0.1:7125 img" ]
    has_line "exec $NAME curl -fsS -m 2 http://127.0.0.1:7130/info" "$(cat "$CALLS")"
    [ "$(tail -n 1 "$CALLS")" = "rm -f $NAME" ]
}

# build

@test "build: the Dockerfile downloads this release's package and checks it against the given sha256" {
    cat > "$BATS_TEST_TMPDIR/docker" << 'EOF'
#!/bin/sh
printf '%s\n' "$*" >> "$DOCKER_CALLS"
EOF
    chmod +x "$BATS_TEST_TMPDIR/docker"
    export PATH="$BATS_TEST_TMPDIR:$PATH"
    run "$SCRIPT" build img:ci v1.2.0-beta.2 86384a3bb2af7162bb250823454a34ae378a82592e4abd98b9e9d641a32a0681 \
        https://r.example.invalid 1.2.0-beta.2 abc123 https://github.com/prestonbrown/helixscreen
    [ "$status" -eq 0 ]
    [ "$(cat "$CALLS")" = "build --build-arg RELEASE=v1.2.0-beta.2 --build-arg RELEASE_SHA256=86384a3bb2af7162bb250823454a34ae378a82592e4abd98b9e9d641a32a0681 --build-arg R2_BASE_URL=https://r.example.invalid --label org.opencontainers.image.source=https://github.com/prestonbrown/helixscreen --label org.opencontainers.image.version=1.2.0-beta.2 --label org.opencontainers.image.revision=abc123 -t img:ci -f $PWD/docker/Dockerfile.homeserver $PWD/docker" ]
}

teardown() {
    # A build that left its server behind must not outlive its test.
    if [ -s "${SERVER_PID_FILE:-}" ]; then
        kill "$(cat "$SERVER_PID_FILE")" 2>/dev/null || true
    fi
}
