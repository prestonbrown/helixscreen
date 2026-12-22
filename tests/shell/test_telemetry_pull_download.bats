#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/telemetry-pull.sh against a fake API: what a pull downloads and keeps.

setup() {
    load helpers
    # The script writes under its own parent directory, so it runs from a copy.
    PROJECT="$BATS_TEST_TMPDIR/project"
    mkdir -p "$PROJECT/scripts"
    cp "$BATS_TEST_DIRNAME/../../scripts/telemetry-pull.sh" "$PROJECT/scripts/"
    export HELIX_TELEMETRY_ADMIN_KEY="test-key"

    mock_command_script curl '
out=""; code=""; url=""
while [ $# -gt 0 ]; do
    case "$1" in
        -o) out=$2; shift ;;
        -w) code=1; shift ;;
        -H) shift ;;
        -*) ;;
        *) url=$1 ;;
    esac
    shift
done
[ -z "$code" ] || { printf 200; exit 0; }
p="events/2025/01/15"
case "$url" in
    */v1/events/list*) echo "{\"keys\":[{\"key\":\"$p/new.json\"},{\"key\":\"$p/cached.json\"},{\"key\":\"$p/empty.json\"}],\"truncated\":false}" ;;
    */v1/events/get*) echo fetched > "$out" ;;
    *) exit 1 ;;
esac'
}

@test "a pull downloads new events, skips files already here and refetches an empty one" {
    local day="$PROJECT/.telemetry-data/events/2025/01/15"
    mkdir -p "$day"
    echo cached > "$day/cached.json"
    : > "$day/empty.json"

    run bash "$PROJECT/scripts/telemetry-pull.sh" --since 2025-01-15 --until 2025-01-15
    [ "$status" -eq 0 ]
    contains "Downloaded:        2" "$output"
    contains "Skipped (cached):  1" "$output"
    [ "$(cat "$day/new.json")" = fetched ]
    [ "$(cat "$day/empty.json")" = fetched ]
    [ "$(cat "$day/cached.json")" = cached ]
}
