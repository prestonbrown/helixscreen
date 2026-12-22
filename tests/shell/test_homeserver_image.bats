#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Decision logic of scripts/ci/homeserver_image.sh, with docker replaced by a
# fake that records its calls. The real build, the container and the registry
# run in CI.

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
    : > "$CALLS"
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

@test "tags: each channel gets its own tags, and only stable gets latest" {
    local row version channel channels want
    for row in '1.1.0|stable|stable|1.1.0 stable latest' \
        '1.2.0-beta.2|beta|beta dev|1.2.0-beta.2 beta dev' \
        '1.2.0-alpha.5|dev|dev|1.2.0-alpha.5 dev'; do
        IFS='|' read -r version channel channels want <<<"$row"
        run "$SCRIPT" tags "$version" "$channel" "$channels"
        [ "$status" -eq 0 ] && [ "${lines[*]}" = "$want" ] || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# has-desktop

MANIFEST_ON='{"version":"1.2.0-beta.2","assets":{"x86-desktop":{"zip_url":"https://r.example.invalid/releases/v1.2.0-beta.2/helixscreen-x86-desktop.zip","zip_sha256":"86384a3bb2af7162bb250823454a34ae378a82592e4abd98b9e9d641a32a0681"}}}'

@test "has-desktop and channel-current refuse a moved-on channel or a package with no sha256" {
    mock_command_script curl 'cat "$MANIFEST"'
    export MANIFEST="$BATS_TEST_TMPDIR/manifest.json"
    local moved="serves version '1.2.0-beta.2', not 1.2.0-beta.1"
    local nosha='{"version":"1.2.0-beta.2","assets":{"x86-desktop":{"zip_url":"https://r.example.invalid/x.zip"}}}'
    local row cmd manifest version want
    for row in "has-desktop|$MANIFEST_ON|1.2.0-beta.1|$moved" \
        "has-desktop|$nosha|1.2.0-beta.2|with no sha256" \
        "channel-current|$MANIFEST_ON|1.2.0-beta.1|$moved"; do
        IFS='|' read -r cmd manifest version want <<<"$row"
        printf '%s\n' "$manifest" > "$MANIFEST"
        run "$SCRIPT" "$cmd" https://r.example.invalid/beta/manifest.json "$version"
        [ "$status" -eq 2 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# channel-current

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
