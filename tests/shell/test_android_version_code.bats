#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/android-version-code.sh — the single definition of the
# Android versionCode packing.
#
# The value tests pin the packing itself: three fixed-width lanes for
# major/minor/patch and a two-digit ordinal for the prerelease suffix, ordered
# so that every prerelease sorts above the last and below the release it leads
# to. Android will not install a lower versionCode than the one on the device,
# and the Play Store will not accept one it has already seen, so a collision
# between two versions is an unpublishable build.
#
# The packing has ONE definition. A second copy in a consumer fails quietly:
# Gradle owns the number that reaches the APK, so the APK stays right while the
# changelog filename generate-whatsnew.sh writes and the one release.yml reads
# back stop matching, and the Play whatsnew artifact is never produced.

SCRIPT="scripts/android-version-code.sh"

# Prereleases in tests/fixtures/version_precedence.txt that this packing
# deliberately refuses. A bare-numeric identifier (`-1`) and a
# dotted-alphanumeric one (`-alpha.beta`) are both valid semver with a defined
# precedence, but neither has a row in the alpha/beta/rc ordinal table, and an
# invented ordinal is how two versions end up sharing a versionCode.
UNENCODABLE_FIXTURE_LINES="1.1.0-1
1.1.0-11
1.1.0-alpha.beta"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    TEST_DIR="$(mktemp -d)"
}

teardown() {
    rm -rf "$TEST_DIR"
}

# Script hygiene

# The packing: one row per ordinal band and lane edge. 1.1.0 packs its triple
# to 1001000, so its ordinals read off the last two digits. A bare stage takes
# N=0, and a release takes 99.
@test "each version packs to its versionCode" {
    local row v want got
    for row in \
        "1.2.3 100200399" \
        "1.1.0-alpha 100100000" \
        "1.1.0-alpha.29 100100029" \
        "1.1.0-beta 100100030" \
        "1.1.0-beta.29 100100059" \
        "1.1.0-rc 100100060" \
        "1.1.0-rc.29 100100089" \
        "0.999.999 99999999" \
        "20.999.999 2099999999"; do
        read -r v want <<<"$row"
        got="$("$SCRIPT" "$v")" || { echo "row: $v was refused"; return 1; }
        [ "$got" = "$want" ] || { echo "row: $v packed to $got, not $want"; return 1; }
    done
}

# Every version in the precedence fixture, in file order
#
# tests/fixtures/version_precedence.txt is the shared ladder the two semver
# comparators assert against (tests/unit/test_version.cpp and
# tests/shell/test_version_compare.bats). The packing has to agree with it
# wherever it encodes a version at all, or the updater and the Play Store
# disagree about which build is newer.

fixture_versions() {
    sed -e 's/#.*//' -e 's/[[:space:]]*$//' tests/fixtures/version_precedence.txt |
        grep -v '^$'
}

is_unencodable() {
    local candidate="$1" line
    while IFS= read -r line; do
        [ "$line" = "$candidate" ] && return 0
    done <<< "$UNENCODABLE_FIXTURE_LINES"
    return 1
}

@test "the precedence fixture packs to strictly increasing codes in file order" {
    local prev=0 v code checked=0
    while IFS= read -r v; do
        if is_unencodable "$v"; then
            continue
        fi
        code="$("$SCRIPT" "$v")"
        if [ "$code" -le "$prev" ]; then
            echo "$v packs to $code, not above the previous line's $prev" >&2
            return 1
        fi
        prev="$code"
        checked=$((checked + 1))
    done <<< "$(fixture_versions)"

    # A fixture that stopped being read, or a sed that ate every line, would
    # otherwise pass having compared nothing.
    [ "$checked" -ge 15 ]
}

# Refused versions. Gradle reads stdout into an integer, so the reason goes to
# stderr. .0 and .01 would collide with another string's code, and a field past
# its lane (minor and patch 999, major 20) would carry into the next.
@test "a version the packing cannot encode is refused, with the reason on stderr" {
    local v out
    for v in 1.1.0-gamma.1 1.1.0-1 1.1.0-11 1.1.0-alpha.beta 1.1.0-rc1 \
        1.1.0-alpha.0 1.1.0-alpha.01 1.1.0-alpha.30 1.1.0-beta.30 1.1.0-rc.30 1.1.0-rc.100 \
        0.1000.0 0.1.1000 21.0.0 1.2 1.2.3.4 1.2.x abc ""; do
        if out="$("$SCRIPT" "$v" 2>"$TEST_DIR/err")"; then
            echo "row: '$v' packed to $out"
            return 1
        fi
        [ -z "$out" ] || { echo "row: '$v' wrote to stdout: $out"; return 1; }
        grep -q "error:" "$TEST_DIR/err" || { echo "row: '$v' gave no error:"; cat "$TEST_DIR/err"; return 1; }
    done
}

# VERSION.txt default

@test "the repo's current VERSION.txt packs without error" {
    # A version that overflows the lanes, or carries a suffix with no ordinal,
    # must be caught here and not at release time after a 2h build.
    run "$SCRIPT"
    [ "$status" -eq 0 ]
    [[ "$output" =~ ^[0-9]+$ ]]
}

# The packing lives in one place: every consumer calls the shared script.

CONSUMERS="android/app/build.gradle
scripts/generate-whatsnew.sh
ios/CMakeLists.txt
.github/workflows/release.yml"

@test "every consumer calls the shared script" {
    # The other half of the gate: deleting the formula is not enough if the
    # file then hardcodes a number or drops the versionCode entirely.
    local missing=""
    while IFS= read -r f; do
        [ -z "$f" ] && continue
        grep -q 'android-version-code\.sh' "$f" || missing="$missing $f"
    done <<< "$CONSUMERS"

    if [ -n "$missing" ]; then
        echo "these files no longer call $SCRIPT:$missing" >&2
        return 1
    fi
}

# The consumers agree with the script

@test "generate-whatsnew.sh writes the filename the workflow looks for" {
    # generate-whatsnew.sh names its output <versionCode>.txt and release.yml
    # reads that path back, so the two must resolve the same number.
    local code out
    code="$("$SCRIPT")"
    out="$TEST_DIR/whatsnew.txt"
    run bash scripts/generate-whatsnew.sh "$out"
    [ "$status" -eq 0 ]
    # The reported versionCode in its summary line must be the shared one.
    [[ "$output" == *"versionCode $code"* ]]
}

# Play Store receives stable releases only

# The job-level `if:` on publish-android, empty when it carries none.
publish_android_condition() {
    python3 - <<'PY'
import yaml
with open(".github/workflows/release.yml") as fh:
    doc = yaml.safe_load(fh)
print(doc["jobs"]["publish-android"].get("if", ""))
PY
}

@test "publish-android uploads on the stable channel only" {
    # A Play versionCode is a one-way ratchet per track, and the trunk's versions
    # lead the stable line: 1.1.0-beta.1 packs to 100100031 while a later 1.0.1
    # hotfix packs to 100000199, so a prerelease reaching Play makes the next
    # stable hotfix unpublishable. Android beta testers sideload from the GitHub
    # release. Nothing goes red on its own here, because publish-android is inert
    # without the service-account secret.
    run publish_android_condition
    [ "$status" -eq 0 ]
    if [ -z "$output" ]; then
        echo "publish-android has no job-level if: condition" >&2
        return 1
    fi
    local stable_only="needs\.release\.outputs\.channel[[:space:]]*==[[:space:]]*'stable'"
    if ! [[ "$output" =~ $stable_only ]]; then
        echo "publish-android if: does not require the stable channel: $output" >&2
        return 1
    fi
}

@test "publish-android can see the channel it gates on" {
    # The condition reads needs.release.outputs.channel, so `release` has to be a
    # dependency of this job and has to declare that output. Either half missing
    # makes the condition silently false and skips every upload.
    run python3 - <<'PY'
import sys, yaml
with open(".github/workflows/release.yml") as fh:
    jobs = yaml.safe_load(fh)["jobs"]
problems = []
if "release" not in (jobs["publish-android"].get("needs") or []):
    problems.append("publish-android does not need the release job")
if "channel" not in (jobs["release"].get("outputs") or {}):
    problems.append("the release job declares no channel output")
for p in problems:
    print(p, file=sys.stderr)
sys.exit(1 if problems else 0)
PY
    [ "$status" -eq 0 ]
}
