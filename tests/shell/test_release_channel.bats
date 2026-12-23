#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for scripts/release-channel.sh
# Verifies the explicit RELEASE_CHANNEL -> R2 channel mapping that replaced the
# old "tag contains a hyphen" rule.

load helpers

SCRIPT="scripts/release-channel.sh"

setup() {
    TEST_DIR="$(mktemp -d)"
}

teardown() {
    rm -rf "$TEST_DIR"
}

# Write a RELEASE_CHANNEL file and return its path via $CHANNEL_FILE
write_channel() {
    CHANNEL_FILE="$TEST_DIR/RELEASE_CHANNEL"
    printf '%s\n' "$1" > "$CHANNEL_FILE"
}

@test "each channel publishes to its own set, and only stable is not a prerelease" {
    local row channel channels pre
    # Beta never trails stable (#2205), and dev follows the devel line, so stable skips it.
    for row in "stable|stable beta|false" "beta|beta dev|true" "dev|dev|true"; do
        IFS='|' read -r channel channels pre <<< "$row"
        write_channel "$channel"
        run "$SCRIPT" --file "$CHANNEL_FILE"
        [ "$status" -eq 0 ] && grep -qx "channel=$channel" <<<"$output" \
            && grep -qx "channels=$channels" <<<"$output" && grep -qx "prerelease=$pre" <<<"$output" \
            || { echo "row $row: $output"; return 1; }
    done
}

@test "a missing, empty or unknown channel is a hard error that publishes nothing" {
    local row content want
    for row in "-|RELEASE_CHANNEL not found" "# only comments|declares no channel" "nightly|unknown channel"; do
        IFS='|' read -r content want <<< "$row"
        rm -f "$TEST_DIR/RELEASE_CHANNEL"
        [ "$content" = - ] || write_channel "$content"
        run "$SCRIPT" --file "$TEST_DIR/RELEASE_CHANNEL"
        [ "$status" -eq 1 ] && [[ "$output" == *"$want"* ]] && [[ "$output" != *"channels="* ]] \
            || { echo "row $row: $output"; return 1; }
    done
}

@test "the tag must agree with the channel" {
    local row channel tag code want
    for row in "stable|v1.0.1-rc.1|1|prerelease suffix" "stable|v1.0.1|0|stable beta" \
        "beta|v1.1.0-rc.1|0|beta dev" "beta|v1.1.0|1|set RELEASE_CHANNEL to stable" \
        "dev|v1.2.0|1|set RELEASE_CHANNEL to stable"; do
        IFS='|' read -r channel tag code want <<< "$row"
        write_channel "$channel"
        run "$SCRIPT" --file "$CHANNEL_FILE" --tag "$tag" --field channels
        [ "$status" -eq "$code" ] && [[ "$output" == *"$want"* ]] \
            || { echo "row $row: status $status: $output"; return 1; }
    done
}

# dev_pub real|placeholder [real|placeholder]: the dev public key files (minisign, then
# post-quantum, which defaults to the first), their paths in $DEV_PUB and $DEV_PQ_PUB.
dev_pub() {
    DEV_PUB="$TEST_DIR/dev.pub"
    DEV_PQ_PUB="$TEST_DIR/dev.pq.pub"
    if [ "$1" = real ]; then
        printf 'untrusted comment: minisign public key 0123456789ABCDEF\nRW%s\n' \
            "$(printf 'A%.0s' $(seq 54))" > "$DEV_PUB"
    else
        printf 'untrusted comment: PLACEHOLDER\nPLACEHOLDER_DEV_PUBLIC_KEY\n' > "$DEV_PUB"
    fi
    if [ "${2:-$1}" = real ]; then
        cp "$BATS_TEST_DIRNAME/../fixtures/release_signing/dev.pq.pub" "$DEV_PQ_PUB"
    else
        printf 'untrusted comment: placeholder: replace me\n' > "$DEV_PQ_PUB"
    fi
}

# signing_for CHANNEL TAG: the signing field for that declaration and tag ("" for none).
signing_for() {
    write_channel "$1"
    local args=(--file "$CHANNEL_FILE" --dev-pubkey "$DEV_PUB" --dev-pq-pubkey "$DEV_PQ_PUB"
        --field signing)
    [ -n "$2" ] && args+=(--tag "$2")
    run "$SCRIPT" "${args[@]}"
    [ "$status" -eq 0 ] || fail "$1 $2: $output"
    echo "$output"
}

@test "only an alpha publishing to dev alone is signed with the dev key" {
    dev_pub real
    local rows=(
        "dev|v1.3.0-alpha.1|dev"
        "dev|v1.3.0-alpha.5.20261124|dev"
        "dev||dev"
        "dev|v1.3.0-beta.1|main"
        "dev|v1.3.0-rc.1|main"
        "beta|v1.2.0-beta.3|main"
        "beta|v1.2.0-alpha.1|main"
        "beta||main"
        "stable|v1.2.0|main"
        "stable||main"
    )
    local row channel tag want got
    for row in "${rows[@]}"; do
        IFS='|' read -r channel tag want <<< "$row"
        got=$(signing_for "$channel" "$tag")
        [ "$got" = "$want" ] || fail "$channel $tag: signing=$got, want $want"
    done
}

@test "until both dev public keys are committed every release signs with the release key" {
    dev_pub placeholder
    [ "$(signing_for dev v1.3.0-alpha.1)" = main ]
    rm -f "$DEV_PUB"
    [ "$(signing_for dev v1.3.0-alpha.1)" = main ]
    dev_pub real placeholder
    [ "$(signing_for dev v1.3.0-alpha.1)" = main ]
    rm -f "$DEV_PQ_PUB"
    [ "$(signing_for dev v1.3.0-alpha.1)" = main ]
    dev_pub placeholder real
    [ "$(signing_for dev v1.3.0-alpha.1)" = main ]
}

@test "release.yml checks the tag against RELEASE_CHANNEL in the plan job, before any build" {
    run python3 - "$BATS_TEST_DIRNAME/../../.github/workflows/release.yml" <<'PY'
import sys, yaml
jobs = yaml.safe_load(open(sys.argv[1]))["jobs"]
steps = jobs["plan"]["steps"]
guard = [i for i, s in enumerate(steps)
         if "release-channel.sh --tag" in s.get("run", "")]
assert guard, "plan has no release-channel.sh --tag step"
assert any("checkout" in s.get("uses", "") for s in steps[:guard[0]]), \
    "plan checks the tag without checking out release-channel.sh"
assert "publish" in str(steps[guard[0]].get("if", "")), "guard is not publish-gated"
PY
    [ "$status" -eq 0 ]
}
